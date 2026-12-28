// Module-owned rootless sandbox-mailbox worker for PicoHandEnhance.apk.
// The companion APK requires ZERO root permissions, ZERO su/exec, and ZERO network permissions.
// Protocol (QHS1 per-request files, eliminates cross-request clobbering):
//   App writes atomically to /data/user_de/0/com.pico.handenhance/files/mailbox/req.<id>.qhs:
//     QHS1\n<req_id>\n<action>\n<arg>\n
//   Worker validates package UID + pinned signing certificate SHA-256 against /data/system/packages.xml,
//   atomically claims req.<id>.qhs -> work.<id>.qhs, executes fixed allow-listed action, and atomically
//   publishes rep.<id>.qhs (with matching UID + SELinux xattr):
//     QHS1\n<req_id>\n<exit_code>\n<payload...>

#include <android/log.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

#ifndef PHE_PINNED_CERT_SHA256
#error "PHE_PINNED_CERT_SHA256 must be defined at compile time to match the companion APK signing certificate SHA-256"
#endif

constexpr const char* kPackageName = "com.pico.handenhance";
constexpr const char kPinnedCertSha256[] = PHE_PINNED_CERT_SHA256;
static_assert(sizeof(kPinnedCertSha256) == 65, "PHE_PINNED_CERT_SHA256 must be a 64-char lowercase hex SHA-256 digest");
constexpr const char* kPackagesXmlPath = "/data/system/packages.xml";
constexpr const char* kUsersRoot = "/data/user_de/0";
constexpr const char* kLockDir = "/data/adb/pico_hand_panel";
constexpr const char* kLockFileName = ".panel.lock";
constexpr const char* kOrigLibPath = "/system/lib64/libHandTracking_orig.so";
constexpr const char* kForwardLoader64Sys = "/system/lib64/libopenxr_forwardloader.so";
constexpr const char* kForwardLoader32Sys = "/system/lib/libopenxr_forwardloader.so";
constexpr const char* kForwardLoader64Mod =
    "/data/adb/modules/pico_hand_enhance/system/lib64/libopenxr_forwardloader.so";
constexpr const char* kForwardLoader32Mod =
    "/data/adb/modules/pico_hand_enhance/system/lib/libopenxr_forwardloader.so";
constexpr const char* kStatusPrimaryDir = "/data/misc/pxr/tracking/quest_hand_cache";
constexpr const char* kStatusFallbackDir = "/data/misc/pvr/quest_hand_cache";
constexpr const char* kStatusFileName = "runtime_status.txt";
constexpr const char* kPropEnable = "persist.pxr.quest_hand.enable";
constexpr const char* kPropDetInterval = "persist.pxr.quest_hand.det_interval";
constexpr const char* kPropMenuGesture = "persist.pxr.quest_hand.menu_gesture";
constexpr const char* kPropReset = "persist.pxr.quest_hand.reset";
constexpr const char* kPropRetry = "persist.pxr.quest_hand.retry";
constexpr const char* kPropMmEnable = "persist.pxr.multimodal.enable";
constexpr const char* kPropMmSuppress = "persist.pxr.multimodal.suppress_held";
constexpr const char* kPropMmSuppressCm = "persist.pxr.multimodal.suppress_cm";
constexpr const char* kPropHandExtEnable = "persist.pxr.hand_ext.enable";
constexpr const char* kPropDominantHand = "persist.pxr.hand_ext.dominant_hand";
constexpr const char* kPropActiveInput = "pvr.active.input_device";
constexpr size_t kMaxRequestBytes = 4096;
constexpr time_t kStaleFileAgeSec = 30;

struct Fd {
    int value;
    explicit Fd(int fd = -1) : value(fd) {}
    ~Fd() {
        if (value >= 0) close(value);
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

// Minimal self-contained FIPS 180-4 SHA-256 (zero external OpenSSL/BoringSSL runtime dependency).
std::string sha256_hex(const uint8_t* data, size_t len) {
    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    auto rotr = [](uint32_t x, uint32_t n) -> uint32_t { return (x >> n) | (x << (32u - n)); };
    auto process_block = [&](const uint8_t blk[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(blk[i * 4]) << 24) |
                   (static_cast<uint32_t>(blk[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(blk[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(blk[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };

    size_t off = 0;
    while (off + 64 <= len) {
        process_block(data + off);
        off += 64;
    }
    uint8_t tail[128] = {};
    const size_t rem = len - off;
    if (rem > 0) std::memcpy(tail, data + off, rem);
    tail[rem] = 0x80u;
    const size_t pad_len = (rem < 56) ? 64 : 128;
    const uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        tail[pad_len - 1 - i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu);
    }
    process_block(tail);
    if (pad_len == 128) process_block(tail + 64);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            out[i * 8 + j] = kHex[(h[i] >> ((7 - j) * 4)) & 0xFu];
        }
    }
    return out;
}

bool hex_decode(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.empty() || (hex.size() % 2) != 0) return false;
    out.resize(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = nib(hex[i * 2]);
        const int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string extract_xml_attr(const std::string& line, const char* attr) {
    const std::string needle = std::string(" ") + attr + "=\"";
    size_t pos = line.find(needle);
    if (pos == std::string::npos) {
        const std::string alt = std::string("\t") + attr + "=\"";
        pos = line.find(alt);
        if (pos == std::string::npos) return {};
        pos += alt.size();
    } else {
        pos += needle.size();
    }
    const size_t end = line.find('"', pos);
    if (end == std::string::npos) return {};
    return line.substr(pos, end - pos);
}

struct FileIdentity {
    bool   valid = false;
    dev_t  dev = 0;
    ino_t  ino = 0;
    off_t  size = 0;
    time_t mtime = 0;
};

bool file_identity_matches(const char* path, const FileIdentity& id) {
    if (!id.valid) return false;
    struct stat st {};
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    return st.st_dev == id.dev && st.st_ino == id.ino &&
           st.st_size == id.size && st.st_mtime == id.mtime;
}

// Rate-limited diagnostic warning to logcat so mismatched APK certs / missing mailbox are never silent.
void log_warn_throttled(const char* key, const char* msg) {
    static std::string last_key;
    static time_t last_ts = 0;
    const time_t now = time(nullptr);
    if (last_key != key || (now - last_ts) >= 30) {
        last_key = key;
        last_ts = now;
        __android_log_print(ANDROID_LOG_WARN, "PicoHandPanel", "%s", msg);
    }
}

// Verify kPackageName's UID and pinned signing certificate SHA-256 directly from /data/system/packages.xml,
// returning the exact verified fd's FileIdentity (eliminates verify-vs-stat TOCTOU).
bool verify_companion_package(uid_t expected_uid, FileIdentity& out_pkg_id) {
    out_pkg_id = {};
    Fd fd(open(kPackagesXmlPath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (fd.value < 0) {
        log_warn_throttled("pkgxml_open", "Cannot open /data/system/packages.xml");
        return false;
    }
    struct stat st {};
    if (fstat(fd.value, &st) != 0 || !S_ISREG(st.st_mode)) return false;

    std::unordered_map<std::string, std::string> cert_by_index;
    bool found_pkg = false;
    uid_t pkg_uid = 0;
    bool in_target_pkg = false;
    bool in_target_sigs = false;
    int sigs_count_attr = -1;
    std::vector<std::pair<std::string, std::string>> pkg_certs;

    auto handle_line = [&](const std::string& line) {
        if (line.find("<cert ") != std::string::npos) {
            const std::string idx = extract_xml_attr(line, "index");
            const std::string key = extract_xml_attr(line, "key");
            if (!idx.empty() && !key.empty()) {
                cert_by_index[idx] = key;
            }
            if (in_target_pkg && in_target_sigs) {
                pkg_certs.emplace_back(idx, key);
            }
        }
        if (line.find("<package ") != std::string::npos) {
            const std::string name = extract_xml_attr(line, "name");
            if (name == kPackageName) {
                const std::string uid_str = extract_xml_attr(line, "userId");
                const std::string shared_uid = extract_xml_attr(line, "sharedUserId");
                if (!uid_str.empty() && shared_uid.empty()) {
                    char* endp = nullptr;
                    const unsigned long v = std::strtoul(uid_str.c_str(), &endp, 10);
                    if (endp && *endp == '\0' && v >= 10000 && v <= 19999) {
                        found_pkg = true;
                        pkg_uid = static_cast<uid_t>(v);
                        in_target_pkg = true;
                        in_target_sigs = false;
                        pkg_certs.clear();
                    }
                }
            }
        } else if (in_target_pkg) {
            if (line.find("<sigs ") != std::string::npos) {
                in_target_sigs = true;
                const std::string cnt = extract_xml_attr(line, "count");
                sigs_count_attr = cnt.empty() ? -1 : std::atoi(cnt.c_str());
            } else if (line.find("</sigs>") != std::string::npos) {
                in_target_sigs = false;
            } else if (line.find("</package>") != std::string::npos) {
                in_target_pkg = false;
                in_target_sigs = false;
            }
        }
    };

    std::string pending;
    char buf[8192];
    ssize_t n;
    while ((n = read(fd.value, buf, sizeof(buf))) != 0) {
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        pending.append(buf, static_cast<size_t>(n));
        size_t pos = 0;
        while (true) {
            const size_t nl = pending.find('\n', pos);
            if (nl == std::string::npos) break;
            handle_line(pending.substr(pos, nl - pos));
            pos = nl + 1;
        }
        if (pos > 0) pending.erase(0, pos);
        if (pending.size() > 262144) return false;
    }
    if (!pending.empty()) handle_line(pending);

    if (!found_pkg || pkg_uid != expected_uid) {
        log_warn_throttled("pkg_uid_mismatch", "Companion package com.pico.handenhance not found or UID mismatch in packages.xml");
        return false;
    }
    if (sigs_count_attr != 1 || pkg_certs.size() != 1) {
        log_warn_throttled("pkg_sig_count", "Companion package com.pico.handenhance does not have exactly 1 signing cert");
        return false;
    }

    std::string hex_key = pkg_certs[0].second;
    if (hex_key.empty()) {
        auto it = cert_by_index.find(pkg_certs[0].first);
        if (it == cert_by_index.end()) {
            log_warn_throttled("pkg_cert_idx", "Companion package cert index unresolved in packages.xml");
            return false;
        }
        hex_key = it->second;
    }
    std::vector<uint8_t> der;
    if (!hex_decode(hex_key, der)) {
        log_warn_throttled("pkg_cert_hex", "Companion package cert hex decode failed");
        return false;
    }
    const std::string got_sha = sha256_hex(der.data(), der.size());
    if (got_sha != kPinnedCertSha256) {
        const std::string msg = "Companion APK signing cert SHA-256 mismatch: installed=" + got_sha
                                + " expected=" + kPinnedCertSha256
                                + " (install matching APK and Magisk module from the same build/release)";
        log_warn_throttled("cert_mismatch", msg.c_str());
        return false;
    }
    out_pkg_id = {true, st.st_dev, st.st_ino, st.st_size, st.st_mtime};
    return true;
}

bool is_safe_id(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s) {
        if (!std::isalnum(c) && c != '-' && c != '_') return false;
    }
    return true;
}

bool is_digits(const std::string& s, size_t max_len) {
    if (s.empty() || s.size() > max_len) return false;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) return false;
    }
    return true;
}

bool write_all(int fd, const std::string& text) {
    size_t done = 0;
    while (done < text.size()) {
        const ssize_t n = write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

std::string read_sysprop(const char* key) {
    char buf[PROP_VALUE_MAX + 1] = {};
    const int n = __system_property_get(key, buf);
    return (n > 0) ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

std::string read_small_file_fd(int fd, size_t max_bytes = 8192) {
    std::string out;
    char buf[1024];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        const size_t avail = (out.size() < max_bytes) ? (max_bytes - out.size()) : 0;
        if (avail == 0) break;
        out.append(buf, std::min(avail, static_cast<size_t>(n)));
    }
    return out;
}

// Symlink-safe fd-relative read of root-owned runtime_status.txt.
std::string read_status_from_dir(const char* dir_path, const char* file_name) {
    Fd dfd(open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (dfd.value < 0) return {};
    struct stat dst {};
    if (fstat(dfd.value, &dst) != 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != 0) return {};
    Fd f(openat(dfd.value, file_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (f.value < 0) return {};
    struct stat fst {};
    if (fstat(f.value, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_uid != 0) return {};
    return read_small_file_fd(f.value, 8192);
}

std::string parse_stat_starttime(const std::string& stat_text) {
    const size_t rparen = stat_text.rfind(')');
    if (rparen == std::string::npos) return {};
    size_t p = rparen + 1;
    const size_t n = stat_text.size();
    for (int field = 3; field <= 22; ++field) {
        while (p < n && (stat_text[p] == ' ' || stat_text[p] == '\t')) ++p;
        if (p >= n) return {};
        const size_t start = p;
        while (p < n && stat_text[p] != ' ' && stat_text[p] != '\t' &&
               stat_text[p] != '\n' && stat_text[p] != '\r') {
            ++p;
        }
        if (field == 22) {
            return stat_text.substr(start, p - start);
        }
    }
    return {};
}

// Identify live pvrtrackingservice by /proc/<pid>/cmdline (NOT comm, which mutates to Binder:<pid>_N)
// and read its /proc/<pid>/stat field 22 (starttime) to detect PID reuse & stale status files.
bool find_live_pvrtrackingservice(pid_t& out_pid, std::string& out_starttime) {
    out_pid = -1;
    out_starttime.clear();
    DIR* dir = opendir("/proc");
    if (!dir) return false;
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (!ent->d_name[0] || !std::isdigit(static_cast<unsigned char>(ent->d_name[0]))) {
            continue;
        }
        bool all_digits = true;
        for (const char* c = ent->d_name; *c; ++c) {
            if (!std::isdigit(static_cast<unsigned char>(*c))) {
                all_digits = false;
                break;
            }
        }
        if (!all_digits) continue;

        const std::string base = std::string("/proc/") + ent->d_name;
        Fd cfd(open((base + "/cmdline").c_str(), O_RDONLY | O_CLOEXEC));
        if (cfd.value < 0) continue;
        char cbuf[512] = {};
        const ssize_t cn = read(cfd.value, cbuf, sizeof(cbuf) - 1);
        if (cn <= 0) continue;
        cbuf[cn] = '\0';
        // argv[0] is NUL-terminated inside cmdline.
        const std::string argv0(cbuf);
        const bool is_target =
            (argv0 == "pvrtrackingservice") ||
            (argv0.size() > 19 && argv0.compare(argv0.size() - 19, 19, "/pvrtrackingservice") == 0);
        if (!is_target) continue;

        Fd sfd(open((base + "/stat").c_str(), O_RDONLY | O_CLOEXEC));
        if (sfd.value < 0) continue;
        const std::string stat_text = read_small_file_fd(sfd.value, 4096);
        const std::string st = parse_stat_starttime(stat_text);
        if (st.empty()) continue;

        out_pid = static_cast<pid_t>(std::strtol(ent->d_name, nullptr, 10));
        out_starttime = st;
        closedir(dir);
        return true;
    }
    closedir(dir);
    return false;
}

int64_t monotonic_now_ms() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

int run_exec(const std::vector<const char*>& argv, std::string* output = nullptr, int timeout_ms = 5000) {
    int pipefd[2] = {-1, -1};
    if (output) {
        if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) != 0) return -1;
    }
    const pid_t pid = fork();
    if (pid == 0) {
        if (output) {
            const int fl = fcntl(pipefd[1], F_GETFL, 0);
            if (fl >= 0) fcntl(pipefd[1], F_SETFL, fl & ~O_NONBLOCK);
            dup2(pipefd[1], STDOUT_FILENO);
            dup2(pipefd[1], STDERR_FILENO);
            close(pipefd[0]);
            close(pipefd[1]);
        } else {
            int dn = open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                dup2(dn, STDERR_FILENO);
                close(dn);
            }
        }
        std::vector<char*> args;
        args.reserve(argv.size() + 1);
        for (const char* s : argv) args.push_back(const_cast<char*>(s));
        args.push_back(nullptr);
        execv(args[0], args.data());
        _exit(127);
    }
    if (output) {
        close(pipefd[1]);
    }
    if (pid < 0) {
        if (output) close(pipefd[0]);
        return -1;
    }

    const int64_t deadline = monotonic_now_ms() + timeout_ms;
    bool timed_out = false;

    if (output) {
        Fd reader(pipefd[0]);
        char buf[1024];
        bool eof = false;
        while (!eof) {
            const int64_t rem = deadline - monotonic_now_ms();
            if (rem <= 0) {
                timed_out = true;
                break;
            }
            pollfd pfd{reader.value, POLLIN, 0};
            const int pr = poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 200)));
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr > 0) {
                while (true) {
                    const ssize_t n = read(reader.value, buf, sizeof(buf));
                    if (n > 0) {
                        const size_t avail = (output->size() < 16384) ? (16384 - output->size()) : 0;
                        if (avail > 0) output->append(buf, std::min(avail, static_cast<size_t>(n)));
                    } else if (n == 0) {
                        eof = true;
                        break;
                    } else {
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        eof = true;
                        break;
                    }
                }
            }
        }
    }

    int status = 0;
    while (true) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (timed_out) return 124;
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (timed_out || monotonic_now_ms() >= deadline) {
            timed_out = true;
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            if (output && output->empty()) {
                *output = "command timed out\n";
            }
            return 124;
        }
        usleep(20000);
    }
}

struct CachedFileHash {
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = -1;
    time_t mtime = 0;
    std::string sha256;
};

bool file_sha256_cached(const char* path, CachedFileHash& cache, std::string& out_hex) {
    Fd fd(open(path, O_RDONLY | O_CLOEXEC));
    if (fd.value < 0) return false;
    struct stat st {};
    if (fstat(fd.value, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 16 * 1024 * 1024) {
        return false;
    }
    if (!cache.sha256.empty() &&
        cache.dev == st.st_dev && cache.ino == st.st_ino &&
        cache.size == st.st_size && cache.mtime == st.st_mtime) {
        out_hex = cache.sha256;
        return true;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
    size_t off = 0;
    while (off < buf.size()) {
        const ssize_t n = read(fd.value, buf.data() + off, buf.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) break;
        off += static_cast<size_t>(n);
    }
    if (off != buf.size()) return false;
    cache.dev = st.st_dev;
    cache.ino = st.st_ino;
    cache.size = st.st_size;
    cache.mtime = st.st_mtime;
    cache.sha256 = sha256_hex(buf.data(), buf.size());
    out_hex = cache.sha256;
    return true;
}

bool is_mm_forwardloader_ready() {
    static CachedFileHash c_sys64, c_mod64, c_sys32, c_mod32;
    std::string h_sys64, h_mod64, h_sys32, h_mod32;
    if (!file_sha256_cached(kForwardLoader64Sys, c_sys64, h_sys64) ||
        !file_sha256_cached(kForwardLoader64Mod, c_mod64, h_mod64) ||
        h_sys64 != h_mod64) {
        return false;
    }
    if (!file_sha256_cached(kForwardLoader32Sys, c_sys32, h_sys32) ||
        !file_sha256_cached(kForwardLoader32Mod, c_mod32, h_mod32) ||
        h_sys32 != h_mod32) {
        return false;
    }
    return true;
}

// Fd-relative directory creation/repair for boot-time post-fs-data.sh:
// opens trusted parent, mkdirat, opens child with O_DIRECTORY|O_NOFOLLOW, verifies uid==0,
// then applies fchown/fchmod/fsetxattr on the validated fd (never follows symlinks or adopts non-root dirs).
bool ensure_root_dir_fd_relative(const char* parent_path, const char* child_name, mode_t mode, const char* selinux_ctx) {
    Fd pfd(open(parent_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (pfd.value < 0) return false;
    struct stat pst {};
    if (fstat(pfd.value, &pst) != 0 || !S_ISDIR(pst.st_mode)) return false;

    if (mkdirat(pfd.value, child_name, mode) != 0 && errno != EEXIST) {
        return false;
    }
    Fd cfd(openat(pfd.value, child_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (cfd.value < 0) {
        // Only remove a non-directory/symlink if owned by root; never blindly unlink arbitrary entries.
        struct stat est {};
        if (fstatat(pfd.value, child_name, &est, AT_SYMLINK_NOFOLLOW) == 0 &&
            !S_ISDIR(est.st_mode) && est.st_uid == 0) {
            if (unlinkat(pfd.value, child_name, 0) == 0 &&
                mkdirat(pfd.value, child_name, mode) == 0) {
                cfd.value = openat(pfd.value, child_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            }
        }
        if (cfd.value < 0) return false;
    }
    struct stat cst {};
    if (fstat(cfd.value, &cst) != 0 || !S_ISDIR(cst.st_mode) || cst.st_uid != 0) {
        return false;
    }
    if (fchown(cfd.value, 0, 0) != 0) {
        std::fprintf(stderr, "pico_hand_panel --init-dirs: fchown(%s/%s) failed errno=%d\n",
                     parent_path, child_name, errno);
        return false;
    }
    if (fchmod(cfd.value, mode) != 0) {
        std::fprintf(stderr, "pico_hand_panel --init-dirs: fchmod(%s/%s) failed errno=%d\n",
                     parent_path, child_name, errno);
        return false;
    }
    if (selinux_ctx && selinux_ctx[0] != '\0') {
        if (fsetxattr(cfd.value, "security.selinux", selinux_ctx, std::strlen(selinux_ctx) + 1, 0) != 0) {
            std::fprintf(stderr, "pico_hand_panel --init-dirs: fsetxattr(%s/%s) failed errno=%d\n",
                         parent_path, child_name, errno);
            return false;
        }
    }
    return true;
}

int64_t boottime_now_ms() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

struct ParsedRtStatus {
    bool present = false;
    bool fresh = false;
    uint64_t status_seq = 0;
    std::vector<std::string> lines;
};

ParsedRtStatus load_rt_candidate(const char* dir_path, bool svc_alive,
                                 const std::string& svc_pid_str, const std::string& svc_start) {
    ParsedRtStatus r;
    const std::string rt = read_status_from_dir(dir_path, kStatusFileName);
    if (rt.empty()) return r;
    r.present = true;
    std::string rt_pid;
    std::string rt_start;
    size_t pos = 0;
    while (pos < rt.size()) {
        size_t nl = rt.find('\n', pos);
        std::string line = (nl == std::string::npos) ? rt.substr(pos) : rt.substr(pos, nl - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) {
            if (line.rfind("pid=", 0) == 0) rt_pid = line.substr(4);
            else if (line.rfind("start_time=", 0) == 0) rt_start = line.substr(11);
            else if (line.rfind("status_seq=", 0) == 0) r.status_seq = std::strtoull(line.substr(11).c_str(), nullptr, 10);
            r.lines.push_back(line);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    r.fresh = svc_alive &&
              !rt_pid.empty() && rt_pid == svc_pid_str &&
              !rt_start.empty() && rt_start == svc_start;
    return r;
}

std::string build_status_payload(bool include_logs = true) {
    pid_t svc_pid = -1;
    std::string svc_start;
    const bool svc_alive = find_live_pvrtrackingservice(svc_pid, svc_start);
    const std::string svc_pid_str = svc_alive ? std::to_string(static_cast<long>(svc_pid)) : std::string();

    // Check BOTH primary and fallback status files against live PID/start_time; when both are
    // fresh within the same service process, prefer the one with higher monotonic status_seq.
    ParsedRtStatus primary = load_rt_candidate(kStatusPrimaryDir, svc_alive, svc_pid_str, svc_start);
    ParsedRtStatus fallback = load_rt_candidate(kStatusFallbackDir, svc_alive, svc_pid_str, svc_start);
    const ParsedRtStatus& chosen =
        (primary.fresh && fallback.fresh) ? ((fallback.status_seq > primary.status_seq) ? fallback : primary) :
        primary.fresh ? primary :
        fallback.fresh ? fallback :
        primary.present ? primary : fallback;

    const bool runtime_fresh = chosen.fresh;
    const std::vector<std::string>& rt_lines = chosen.lines;

    std::string out;
    out += std::string("service_alive=") + (svc_alive ? "1" : "0") + "\n";
    out += "service_pid=" + svc_pid_str + "\n";
    out += "service_start_time=" + svc_start + "\n";
    out += std::string("runtime_fresh=") + (runtime_fresh ? "1" : "0") + "\n";
    out += "prop_enable=" + read_sysprop(kPropEnable) + "\n";
    out += "prop_det_interval=" + read_sysprop(kPropDetInterval) + "\n";
    out += "prop_menu_gesture=" + read_sysprop(kPropMenuGesture) + "\n";
    out += "prop_mm_enable=" + read_sysprop(kPropMmEnable) + "\n";
    out += "prop_mm_suppress=" + read_sysprop(kPropMmSuppress) + "\n";
    out += "prop_mm_suppress_cm=" + read_sysprop(kPropMmSuppressCm) + "\n";
    out += "prop_hand_ext_enable=" + read_sysprop(kPropHandExtEnable) + "\n";
    out += "prop_dominant_hand=" + read_sysprop(kPropDominantHand) + "\n";
    out += "active_input_device=" + read_sysprop(kPropActiveInput) + "\n";
    struct stat ost {};
    const bool orig_exists = (stat(kOrigLibPath, &ost) == 0 && S_ISREG(ost.st_mode) && ost.st_size > 4096);
    out += std::string("orig_exists=") + (orig_exists ? "1" : "0") + "\n";
    out += std::string("mm_layer_installed=") + (is_mm_forwardloader_ready() ? "1" : "0") + "\n";

    for (const std::string& line : rt_lines) {
        out += "__RT__" + line + "\n";
    }

    if (include_logs && svc_alive) {
        std::string logs;
        run_exec({"/system/bin/logcat", "-d", "--pid", svc_pid_str.c_str(),
                  "-s", "QuestHandTracking", "-t", "8"}, &logs);
        size_t pos = 0;
        while (pos < logs.size()) {
            size_t nl = logs.find('\n', pos);
            std::string line = (nl == std::string::npos) ? logs.substr(pos) : logs.substr(pos, nl - pos);
            while (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty() && line.rfind("--------- beginning of", 0) != 0) {
                out += "__LOG__" + line + "\n";
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }
    return out;
}

bool owned(int fd, uid_t uid, bool is_dir) {
    struct stat st {};
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_uid != uid) return false;
    return is_dir ? S_ISDIR(st.st_mode) : (S_ISREG(st.st_mode) && st.st_nlink == 1);
}

// Resolve app UID, verify pinned signing cert in /data/system/packages.xml, and open mailbox safely.
int open_mailbox(uid_t& out_uid, ino_t& out_ino, FileIdentity& out_pkg_id) {
    out_pkg_id = {};
    Fd users(open(kUsersRoot, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (users.value < 0) return -1;
    Fd app(openat(users.value, kPackageName, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (app.value < 0) return -1;
    struct stat ast {};
    if (fstat(app.value, &ast) != 0 || !S_ISDIR(ast.st_mode) || ast.st_uid < 10000 || ast.st_uid > 19999) {
        return -1;
    }
    const uid_t uid = ast.st_uid;
    if (!verify_companion_package(uid, out_pkg_id) || !out_pkg_id.valid) {
        return -1;
    }
    Fd files(openat(app.value, "files", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!owned(files.value, uid, true)) return -1;
    int mb = openat(files.value, "mailbox", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (!owned(mb, uid, true)) {
        if (mb >= 0) close(mb);
        return -1;
    }
    struct stat mst {};
    if (fstat(mb, &mst) != 0) {
        close(mb);
        return -1;
    }
    out_uid = uid;
    out_ino = mst.st_ino;
    return mb;
}

struct Request {
    std::string id;
    std::string action;
    std::string arg;
};

bool has_prefix(const std::string& s, const char* pfx) {
    const size_t n = std::strlen(pfx);
    return s.size() >= n && s.compare(0, n, pfx) == 0;
}

bool has_suffix(const std::string& s, const char* sfx) {
    const size_t n = std::strlen(sfx);
    return s.size() >= n && s.compare(s.size() - n, n, sfx) == 0;
}

// Atomically claim the earliest pending req.<id>.qhs -> work.<id>.qhs, and prune stale replies/work files.
bool receive_request(int mb_fd, uid_t uid, Request& req) {
    const int dup_fd = dup(mb_fd);
    if (dup_fd < 0) return false;
    lseek(dup_fd, 0, SEEK_SET);
    DIR* dir = fdopendir(dup_fd);
    if (!dir) {
        close(dup_fd);
        return false;
    }

    const time_t now = time(nullptr);
    std::vector<std::string> req_ids;
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (has_prefix(name, "req.") && has_suffix(name, ".qhs")) {
            const std::string id = name.substr(4, name.size() - 8);
            if (is_safe_id(id)) {
                req_ids.push_back(id);
            }
        } else if ((has_prefix(name, "rep.") || has_prefix(name, "work.")) && has_suffix(name, ".qhs")) {
            struct stat st {};
            if (fstatat(mb_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISREG(st.st_mode) && st.st_uid == uid &&
                now > st.st_mtime && (now - st.st_mtime) > kStaleFileAgeSec) {
                unlinkat(mb_fd, name.c_str(), 0);
            }
        }
    }
    closedir(dir);

    std::sort(req_ids.begin(), req_ids.end());

    for (const std::string& id : req_ids) {
        const std::string req_name = "req." + id + ".qhs";
        const std::string work_name = "work." + id + ".qhs";

        struct stat rst {};
        if (fstatat(mb_fd, req_name.c_str(), &rst, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(rst.st_mode) || rst.st_uid != uid || rst.st_nlink != 1) {
            continue;
        }
        if (now > rst.st_mtime && (now - rst.st_mtime) > kStaleFileAgeSec) {
            unlinkat(mb_fd, req_name.c_str(), 0);
            continue;
        }
        if (renameat(mb_fd, req_name.c_str(), mb_fd, work_name.c_str()) != 0) {
            continue;
        }

        Fd in(openat(mb_fd, work_name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        const bool ok_owned = owned(in.value, uid, false);
        unlinkat(mb_fd, work_name.c_str(), 0);
        if (!ok_owned) continue;

        std::string text;
        char buf[1024];
        ssize_t n;
        while ((n = read(in.value, buf, sizeof(buf))) > 0) {
            text.append(buf, static_cast<size_t>(n));
            if (text.size() > kMaxRequestBytes) break;
        }
        if (n != 0 || text.size() > kMaxRequestBytes) continue;

        std::vector<std::string> lines;
        size_t pos = 0;
        while (pos <= text.size()) {
            size_t nl = text.find('\n', pos);
            std::string line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        if (lines.size() < 3 || lines[0] != "QHS1") continue;
        if (!is_safe_id(lines[1]) || lines[1] != id || lines[2].empty()) continue;
        // Optional 5th line: boot-scoped elapsedRealtime deadline (ms). Discard expired pending commands.
        if (lines.size() >= 5 && !lines[4].empty() && is_digits(lines[4], 20)) {
            const int64_t deadline_ms = std::strtoll(lines[4].c_str(), nullptr, 10);
            const int64_t now_boot_ms = boottime_now_ms();
            if (now_boot_ms > 0 && deadline_ms > 0 && now_boot_ms > deadline_ms) {
                continue;
            }
        }
        req.id = lines[1];
        req.action = lines[2];
        req.arg = (lines.size() >= 4) ? lines[3] : std::string();
        return true;
    }
    return false;
}

bool publish_reply(int mb_fd, uid_t uid, const std::string& id, int exit_code, const std::string& body) {
    const std::string payload = "QHS1\n" + id + "\n" + std::to_string(exit_code) + "\n" + body;
    const std::string tmp = "rep." + id + "." + std::to_string(static_cast<long>(getpid())) + ".new";
    const std::string final_name = "rep." + id + ".qhs";
    unlinkat(mb_fd, tmp.c_str(), 0);
    Fd out(openat(mb_fd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (out.value < 0) return false;

    char label[256] = {};
    const ssize_t llen = fgetxattr(mb_fd, "security.selinux", label, sizeof(label));
    bool ok = write_all(out.value, payload) &&
              fchown(out.value, uid, uid) == 0 &&
              fchmod(out.value, 0600) == 0;
    if (ok && llen > 0) {
        ok = (fsetxattr(out.value, "security.selinux", label, static_cast<size_t>(llen), 0) == 0);
    }
    if (ok) {
        ok = (renameat(mb_fd, tmp.c_str(), mb_fd, final_name.c_str()) == 0);
    }
    if (!ok) {
        unlinkat(mb_fd, tmp.c_str(), 0);
    }
    return ok;
}

void handle_request(int mb_fd, uid_t uid, const Request& req) {
    int rc = 0;
    bool include_logs = false;
    std::string err_msg;

    if (req.action == "status") {
        rc = 0;
        include_logs = true;
    } else if (req.action == "status_poll") {
        rc = 0;
        include_logs = false;
    } else if (req.action == "set_enable") {
        if (req.arg != "0" && req.arg != "1") {
            rc = 2;
            err_msg = "invalid enable value\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropEnable, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "set_det_interval") {
        if (req.arg.size() != 1 || req.arg[0] < '1' || req.arg[0] > '6') {
            rc = 2;
            err_msg = "invalid det_interval value\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropDetInterval, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "set_menu_gesture") {
        if (req.arg != "pico" && req.arg != "quest" && req.arg != "off") {
            rc = 2;
            err_msg = "invalid menu_gesture value\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropMenuGesture, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "reset_calib") {
        if (!is_digits(req.arg, 20)) {
            rc = 2;
            err_msg = "invalid reset token\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropReset, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "retry_backend") {
        if (!is_digits(req.arg, 20)) {
            rc = 2;
            err_msg = "invalid retry token\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropRetry, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "set_mm_enable") {
        if (req.arg != "0" && req.arg != "1") {
            rc = 2;
            err_msg = "invalid mm_enable value\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropMmEnable, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "set_mm_suppress") {
        if (req.arg != "0" && req.arg != "1") {
            rc = 2;
            err_msg = "invalid mm_suppress value\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropMmSuppress, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "set_mm_suppress_cm") {
        const int cm = is_digits(req.arg, 2) ? std::atoi(req.arg.c_str()) : -1;
        if (cm < 3 || cm > 35) {
            rc = 2;
            err_msg = "invalid mm_suppress_cm value\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropMmSuppressCm, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "set_hand_ext_enable") {
        if (req.arg != "0" && req.arg != "1") {
            rc = 2;
            err_msg = "invalid hand_ext_enable value\n";
        } else {
            rc = run_exec({"/system/bin/setprop", kPropHandExtEnable, req.arg.c_str()}, &err_msg);
        }
    } else if (req.action == "set_dominant_hand") {
        if (req.arg != "auto" && req.arg != "left" && req.arg != "right") {
            rc = 2;
            err_msg = "invalid dominant_hand value\n";
        } else {
            const char* val = (req.arg == "auto") ? "" : req.arg.c_str();
            rc = run_exec({"/system/bin/setprop", kPropDominantHand, val}, &err_msg);
        }
    } else if (req.action == "restart_service") {
        include_logs = true;
        pid_t old_pid = -1;
        std::string old_start;
        const bool was_alive = find_live_pvrtrackingservice(old_pid, old_start);
        // Single init-managed atomic restart operation (no stop+sleep+start gap).
        rc = run_exec({"/system/bin/setprop", "ctl.restart", "pvrtrackingservice"}, &err_msg, 4000);
        if (rc == 0) {
            bool confirmed_restarted = false;
            const int64_t wait_until = monotonic_now_ms() + 5000;
            while (monotonic_now_ms() < wait_until) {
                usleep(150000);
                pid_t new_pid = -1;
                std::string new_start;
                if (find_live_pvrtrackingservice(new_pid, new_start)) {
                    if (!was_alive || new_pid != old_pid || new_start != old_start) {
                        confirmed_restarted = true;
                        break;
                    }
                }
            }
            if (!confirmed_restarted) {
                rc = 1;
                err_msg = "pvrtrackingservice did not confirm new PID after restart\n";
            }
        }
    } else {
        rc = 2;
        err_msg = "unknown action\n";
    }

    std::string body = (rc == 0) ? build_status_payload(include_logs) : err_msg;
    publish_reply(mb_fd, uid, req.id, rc, body);
}

bool revalidate_mailbox_and_pkg(const std::string& mb_path, uid_t uid, ino_t ino, FileIdentity& pkg_id) {
    struct stat cur_st {};
    if (lstat(mb_path.c_str(), &cur_st) != 0 || !S_ISDIR(cur_st.st_mode) ||
        cur_st.st_ino != ino || cur_st.st_uid != uid) {
        return false;
    }
    if (file_identity_matches(kPackagesXmlPath, pkg_id)) {
        return true;
    }
    FileIdentity refreshed_id{};
    if (verify_companion_package(uid, refreshed_id) && refreshed_id.valid) {
        pkg_id = refreshed_id;
        return true;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    if (getuid() != 0) return 2;

    // Boot-time fd-relative directory creation/repair invoked by post-fs-data.sh.
    if (argc == 2 && std::strcmp(argv[1], "--init-dirs") == 0) {
        const bool ok_primary = ensure_root_dir_fd_relative(
            "/data/misc/pxr/tracking", "quest_hand_cache", 0775, "u:object_r:data_misc_pxr_file:s0");
        const bool ok_fallback = ensure_root_dir_fd_relative(
            "/data/misc/pvr", "quest_hand_cache", 0700, "");
        const bool ok_lock = ensure_root_dir_fd_relative(
            "/data/adb", "pico_hand_panel", 0700, "");
        if (!ok_primary || !ok_lock) {
            std::fprintf(stderr, "pico_hand_panel --init-dirs failed (primary=%d fallback=%d lock=%d)\n",
                         ok_primary ? 1 : 0, ok_fallback ? 1 : 0, ok_lock ? 1 : 0);
            return 1;
        }
        return 0;
    }

    // Acquire singleton lock inside root-private directory (/data/adb/pico_hand_panel).
    // Reserve exit code 6 STRICTLY for EWOULDBLOCK/EAGAIN (another instance already holds lock);
    // return 7 for transient open/setup errors so service.sh retries instead of exiting forever.
    (void)mkdir(kLockDir, 0700);
    Fd lock_dir(open(kLockDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (lock_dir.value < 0) {
        return 7;
    }
    struct stat ldst {};
    if (fstat(lock_dir.value, &ldst) != 0 || !S_ISDIR(ldst.st_mode) || ldst.st_uid != 0) {
        return 7;
    }
    (void)fchmod(lock_dir.value, 0700);

    Fd lock(openat(lock_dir.value, kLockFileName, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (lock.value < 0) {
        return 7;
    }
    if (flock(lock.value, LOCK_EX | LOCK_NB) != 0) {
        return (errno == EWOULDBLOCK || errno == EAGAIN) ? 6 : 7;
    }

    const std::string mb_path = std::string(kUsersRoot) + "/" + kPackageName + "/files/mailbox";

    while (true) {
        uid_t uid = 0;
        ino_t ino = 0;
        FileIdentity pkg_id{};
        int mb_fd = open_mailbox(uid, ino, pkg_id);
        if (mb_fd < 0) {
            sleep(2);
            continue;
        }
        Fd mb_guard(mb_fd);

        Fd inot(inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
        int wd = -1;
        if (inot.value >= 0) {
            wd = inotify_add_watch(inot.value, mb_path.c_str(), IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE_SELF);
        }

        // Drain any already-pending requests, re-verifying mailbox + packages.xml identity before each dispatch.
        Request req;
        bool detached = false;
        while (true) {
            if (!revalidate_mailbox_and_pkg(mb_path, uid, ino, pkg_id)) {
                detached = true;
                break;
            }
            if (!receive_request(mb_fd, uid, req)) break;
            if (!revalidate_mailbox_and_pkg(mb_path, uid, ino, pkg_id)) {
                detached = true;
                break;
            }
            handle_request(mb_fd, uid, req);
        }
        if (detached) continue;

        while (true) {
            if (wd >= 0) {
                pollfd pfd{inot.value, POLLIN, 0};
                const int pr = poll(&pfd, 1, 2000);
                if (pr > 0 && (pfd.revents & POLLIN)) {
                    alignas(inotify_event) char evbuf[1024];
                    while (read(inot.value, evbuf, sizeof(evbuf)) > 0) {}
                }
            } else {
                usleep(100000);
            }

            if (!revalidate_mailbox_and_pkg(mb_path, uid, ino, pkg_id)) {
                break;
            }

            while (receive_request(mb_fd, uid, req)) {
                if (!revalidate_mailbox_and_pkg(mb_path, uid, ino, pkg_id)) {
                    detached = true;
                    break;
                }
                handle_request(mb_fd, uid, req);
            }
            if (detached) break;
        }
    }
    return 0;
}
