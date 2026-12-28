package com.pico.handenhance;

import android.content.Context;
import android.os.SystemClock;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Rootless QHS1 mailbox IPC using per-request files (req.<id>.qhs / rep.<id>.qhs)
 * inside the device-protected app sandbox so overlapping requests never clobber each other.
 * Zero root permission, zero su/process execution, zero network permission.
 */
final class MailboxClient {

    static final String ACTION_STATUS = "status";
    static final String ACTION_STATUS_POLL = "status_poll";
    static final String ACTION_SET_ENABLE = "set_enable";
    static final String ACTION_SET_DET_INTERVAL = "set_det_interval";
    static final String ACTION_SET_MENU_GESTURE = "set_menu_gesture";
    static final String ACTION_RESET_CALIB = "reset_calib";
    static final String ACTION_RETRY_BACKEND = "retry_backend";
    static final String ACTION_SET_MM_ENABLE = "set_mm_enable";
    static final String ACTION_SET_MM_SUPPRESS = "set_mm_suppress";
    static final String ACTION_SET_MM_SUPPRESS_CM = "set_mm_suppress_cm";
    static final String ACTION_SET_HAND_EXT_ENABLE = "set_hand_ext_enable";
    static final String ACTION_SET_DOMINANT_HAND = "set_dominant_hand";
    static final String ACTION_RESTART_SERVICE = "restart_service";

    private static final int MAX_LOG_LINES = 8;

    private final Context appContext;
    private final File mailboxDir;
    private final AtomicLong reqSeq = new AtomicLong(1L);
    private final Object publishLock = new Object();
    private volatile boolean closed = false;

    MailboxClient(Context context) {
        appContext = context.getApplicationContext();
        File baseDir = context.createDeviceProtectedStorageContext().getFilesDir();
        mailboxDir = new File(baseDir, "mailbox");
        mailboxDir.mkdirs();
    }

    void close() {
        synchronized (publishLock) {
            closed = true;
        }
    }

    StatusSnapshot readStatus() {
        Reply rep = send(ACTION_STATUS, "", 4000L);
        if (rep.exitCode != 0) {
            return StatusSnapshot.unreachable(rep.body.trim());
        }
        StatusSnapshot s = parseStatus(rep.body);
        s.hasLogs = true;
        return s;
    }

    StatusSnapshot readStatusFast() {
        Reply rep = send(ACTION_STATUS_POLL, "", 2500L);
        if (rep.exitCode != 0) {
            return StatusSnapshot.unreachable(rep.body.trim());
        }
        return parseStatus(rep.body);
    }

    static StatusSnapshot parseStatus(String body) {
        StatusSnapshot s = new StatusSnapshot();
        String[] rawLines = body.split("\\r?\\n");
        for (String raw : rawLines) {
            String line = raw.trim();
            if (line.isEmpty()) {
                continue;
            }
            if (line.startsWith("service_alive=")) {
                s.serviceAlive = "1".equals(line.substring(14).trim());
            } else if (line.startsWith("service_pid=")) {
                s.servicePid = line.substring(12).trim();
            } else if (line.startsWith("service_start_time=")) {
                s.serviceStartTime = line.substring(19).trim();
            } else if (line.startsWith("runtime_fresh=")) {
                s.runtimeFresh = "1".equals(line.substring(14).trim());
            } else if (line.startsWith("prop_enable=")) {
                s.enableVal = line.substring(12).trim();
            } else if (line.startsWith("prop_det_interval=")) {
                s.detIntervalVal = line.substring(18).trim();
            } else if (line.startsWith("prop_menu_gesture=")) {
                s.menuGestureVal = line.substring(18).trim();
            } else if (line.startsWith("prop_mm_enable=")) {
                s.mmEnableVal = line.substring(15).trim();
            } else if (line.startsWith("prop_mm_suppress=")) {
                s.mmSuppressVal = line.substring(17).trim();
            } else if (line.startsWith("prop_mm_suppress_cm=")) {
                s.mmSuppressCmVal = line.substring(20).trim();
            } else if (line.startsWith("prop_hand_ext_enable=")) {
                s.handExtEnableVal = line.substring(21).trim();
            } else if (line.startsWith("prop_dominant_hand=")) {
                s.dominantHandVal = line.substring(19).trim();
            } else if (line.startsWith("active_input_device=")) {
                s.activeInputDevice = line.substring(20).trim();
            } else if (line.startsWith("orig_exists=")) {
                s.origLibExists = "1".equals(line.substring(12).trim());
            } else if (line.startsWith("mm_layer_installed=")) {
                s.mmLayerInstalled = "1".equals(line.substring(19).trim());
            } else if (line.startsWith("__RT__")) {
                String kv = line.substring(6);
                if (kv.startsWith("active=")) {
                    s.activeBackend = kv.substring(7).trim();
                } else if (kv.startsWith("desired=")) {
                    s.desiredBackend = kv.substring(8).trim();
                } else if (kv.startsWith("state=")) {
                    s.runtimeState = kv.substring(6).trim();
                } else if (kv.startsWith("pid=")) {
                    s.pid = kv.substring(4).trim();
                } else if (kv.startsWith("start_time=")) {
                    s.startTime = kv.substring(11).trim();
                } else if (kv.startsWith("quest_ready=")) {
                    s.questReady = kv.substring(12).trim();
                } else if (kv.startsWith("quest_degraded=")) {
                    s.questDegraded = kv.substring(15).trim();
                } else if (kv.startsWith("stock_ready=")) {
                    s.stockReady = kv.substring(12).trim();
                } else if (kv.startsWith("stock_initializing=")) {
                    s.stockInitializing = kv.substring(19).trim();
                } else if (kv.startsWith("stock_failed=")) {
                    s.stockFailed = kv.substring(13).trim();
                } else if (kv.startsWith("det_interval=")) {
                    s.rtDetInterval = kv.substring(13).trim();
                } else if (kv.startsWith("menu_gesture=")) {
                    s.rtMenuGesture = kv.substring(13).trim();
                } else if (kv.startsWith("last_reset_applied=")) {
                    s.lastResetApplied = kv.substring(19).trim();
                } else if (kv.startsWith("last_retry_applied=")) {
                    s.lastRetryApplied = kv.substring(19).trim();
                } else if (kv.startsWith("controller_mode=")) {
                    s.controllerMode = kv.substring(16).trim();
                } else if (kv.startsWith("switch_gen=")) {
                    try {
                        s.switchGen = Long.parseLong(kv.substring(11).trim());
                    } catch (NumberFormatException ignored) {
                    }
                }
            } else if (line.startsWith("__LOG__")) {
                s.logLines.add(line.substring(7));
            }
        }
        while (s.logLines.size() > MAX_LOG_LINES) {
            s.logLines.remove(0);
        }
        return s;
    }

    Reply send(String action, String arg, long timeoutMs) {
        if (closed || Thread.currentThread().isInterrupted()) {
            return new Reply(-1, appContext.getString(R.string.ipc_cancelled));
        }
        if (mailboxDir == null) {
            return new Reply(-1, appContext.getString(R.string.ipc_sandbox_uninit));
        }
        if (!mailboxDir.isDirectory() && !mailboxDir.mkdirs()) {
            return new Reply(-1, appContext.getString(R.string.ipc_sandbox_mkdir_failed));
        }

        final long seq = reqSeq.getAndIncrement();
        final String reqId = String.format(java.util.Locale.US, "r%016d_%06d",
                SystemClock.elapsedRealtimeNanos() & 0x7FFFFFFFFFFFFFFFL, seq);
        final long deadlineMs = SystemClock.elapsedRealtime() + timeoutMs;
        final String wire = "QHS1\n" + reqId + "\n" + action + "\n"
                + (arg == null ? "" : arg) + "\n" + deadlineMs + "\n";

        final File tmpReq = new File(mailboxDir, "req." + reqId + ".tmp");
        final File reqFile = new File(mailboxDir, "req." + reqId + ".qhs");
        final File replyFile = new File(mailboxDir, "rep." + reqId + ".qhs");

        synchronized (publishLock) {
            if (closed || Thread.currentThread().isInterrupted()) {
                return new Reply(-1, appContext.getString(R.string.ipc_cancelled));
            }
            try {
                Files.write(tmpReq.toPath(), wire.getBytes(StandardCharsets.UTF_8));
                try {
                    Files.move(tmpReq.toPath(), reqFile.toPath(),
                            StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                } catch (IOException atomicUnsupported) {
                    Files.move(tmpReq.toPath(), reqFile.toPath(), StandardCopyOption.REPLACE_EXISTING);
                }
            } catch (IOException e) {
                tmpReq.delete();
                return new Reply(-1, appContext.getString(R.string.ipc_write_failed, String.valueOf(e.getMessage())));
            }
        }

        boolean cancelled = false;
        while (SystemClock.elapsedRealtime() < deadlineMs) {
            if (closed || Thread.currentThread().isInterrupted()) {
                cancelled = true;
                break;
            }
            Reply parsed = tryReadMatchingReply(replyFile, reqId);
            if (parsed != null) {
                replyFile.delete();
                return parsed;
            }
            try {
                Thread.sleep(30L);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
                cancelled = true;
                break;
            }
        }

        // Clean up only our own unpicked request/reply files. If reqFile was already claimed by the daemon,
        // the command outcome is unknown rather than guaranteed-unapplied.
        final boolean unpicked = reqFile.delete();
        replyFile.delete();
        if (cancelled) {
            return new Reply(-1, appContext.getString(
                    unpicked ? R.string.ipc_cancelled : R.string.ipc_cancelled_unknown));
        }
        return new Reply(-1, appContext.getString(
                unpicked ? R.string.ipc_unreachable : R.string.ipc_timeout_picked));
    }

    private static Reply tryReadMatchingReply(File replyFile, String expectedId) {
        if (!replyFile.isFile()) {
            return null;
        }
        try {
            String text = new String(Files.readAllBytes(replyFile.toPath()), StandardCharsets.UTF_8);
            int p1 = text.indexOf('\n');
            if (p1 < 0 || !"QHS1".equals(text.substring(0, p1))) {
                return null;
            }
            int p2 = text.indexOf('\n', p1 + 1);
            if (p2 < 0) {
                return null;
            }
            String id = text.substring(p1 + 1, p2);
            if (!expectedId.equals(id)) {
                return null;
            }
            int p3 = text.indexOf('\n', p2 + 1);
            if (p3 < 0) {
                return null;
            }
            int code = Integer.parseInt(text.substring(p2 + 1, p3).trim());
            String body = text.substring(p3 + 1);
            return new Reply(code, body);
        } catch (Exception ignored) {
            return null;
        }
    }

    static final class Reply {
        final int exitCode;
        final String body;

        Reply(int exitCode, String body) {
            this.exitCode = exitCode;
            this.body = body == null ? "" : body;
        }
    }
}
