package com.pico.handenhance;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Rootless companion UI for Quest 2 v2.10.0 HTA <-> Stock PICO hand tracking hot-switch.
 * Uses only app-sandbox file mailbox IPC (QHS1 protocol); requires NO root permission,
 * NO su/ProcessBuilder execution, and NO network permissions.
 */
public class MainActivity extends Activity {

    private static final String QUEST = "QUEST";
    private static final String STOCK = "STOCK";
    private static final String[] CM_VALUES = {"10", "13", "16", "20"};
    private static final String[] DOM_VALUES = {"auto", "right", "left"};
    private static final String[] MENU_GESTURE_VALUES = {"pico", "quest", "off"};

    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final SimpleDateFormat clock = new SimpleDateFormat("HH:mm:ss", Locale.US);
    private static final AtomicLong ACTION_TOKEN_SEQ = new AtomicLong(0L);
    private final AtomicLong activeOpGen = new AtomicLong(0L);
    private volatile boolean destroyed = false;
    private volatile boolean allowQuestCancel = false;
    private volatile boolean restartingService = false;
    private boolean resumed = false;
    private boolean statusPollInFlight = false;
    private String lastLogRefreshClock = "";

    private MailboxClient mailbox;
    private StatusSnapshot last;
    private boolean busy = false;

    private static String nextActionToken() {
        long ms = Math.max(1L, System.currentTimeMillis());
        long seq = ACTION_TOKEN_SEQ.incrementAndGet() % 1000L;
        return String.valueOf(ms * 1000L + seq);
    }

    private final Runnable autoSyncRunnable = () -> {
        if (!destroyed && resumed && !busy && !restartingService && !statusPollInFlight) {
            refreshStatusFast();
        }
    };

    private AmbientView ambient;
    private LinearLayout headerPill;
    private StatusDot headerDot;
    private TextView headerState;
    private ActionButton btnRefresh;

    private Pill chipPid;
    private Pill chipRuntime;
    private Pill chipInput;
    private Pill chipCtrl;
    private Pill chipLib;

    private EngineOption optQuest;
    private EngineOption optStock;
    private LinearLayout engineBanner;
    private TextView engineBannerText;

    private SegmentedControl detControl;
    private TextView detDesc;
    private TextView detMeta;

    private SegmentedControl menuGestureControl;
    private TextView menuGestureDesc;
    private TextView menuGestureMeta;

    private Pill mmBadge;
    private TextView mmMeta;
    private ToggleRow mmEnableRow;
    private ToggleRow mmSuppressRow;
    private SegmentedControl mmCmControl;
    private TextView mmCmMeta;

    private Pill handExtBadge;
    private TextView handExtMeta;
    private ToggleRow handExtEnableRow;
    private SegmentedControl dominantHandControl;
    private ActionButton btnVrTest;

    private ActionButton btnReset;
    private TextView resetMeta;
    private ActionButton btnRetry;
    private TextView retryMeta;
    private ActionButton btnRestart;

    private LinearLayout logList;
    private StatusDot logDot;
    private TextView logState;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        last = StatusSnapshot.connecting(getString(R.string.ipc_connecting));
        mailbox = new MailboxClient(this);
        setContentView(buildContentView());
        applySnapshot(last);
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        if (!busy && !statusPollInFlight) {
            refreshStatus(false);
        } else {
            scheduleAutoSync();
        }
    }

    @Override
    protected void onPause() {
        resumed = false;
        mainHandler.removeCallbacks(autoSyncRunnable);
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        destroyed = true;
        resumed = false;
        mailbox.close();
        mainHandler.removeCallbacksAndMessages(null);
        executor.shutdownNow();
        super.onDestroy();
    }

    private void scheduleAutoSync() {
        mainHandler.removeCallbacks(autoSyncRunnable);
        if (destroyed || !resumed) return;
        StatusSnapshot s = last;
        boolean fresh = s != null && s.serviceAlive && s.runtimeFresh;
        boolean requestedQuest = s == null || !"0".equals(s.enableVal);
        boolean activeQuest = (fresh && !s.activeBackend.isEmpty())
                ? QUEST.equals(s.activeBackend)
                : requestedQuest;
        boolean stockLoading = fresh && "1".equals(s.stockInitializing);
        boolean mismatch = fresh && !s.activeBackend.isEmpty() && (activeQuest != requestedQuest);
        String wantDet = (s == null || s.detIntervalVal.isEmpty()) ? "3" : s.detIntervalVal;
        boolean detPending = fresh && !s.rtDetInterval.isEmpty() && !wantDet.equals(s.rtDetInterval);
        String wantMg = (s == null) ? "pico" : normalizeMenuGesture(s.menuGestureVal);
        String rtMg = (s == null || s.rtMenuGesture.isEmpty()) ? "" : normalizeMenuGesture(s.rtMenuGesture);
        boolean mgPending = fresh && !rtMg.isEmpty() && !wantMg.equals(rtMg);
        long delayMs = (!fresh || mismatch || stockLoading || detPending || mgPending) ? 1500L : 4000L;
        mainHandler.postDelayed(autoSyncRunnable, delayMs);
    }

    // ------------------------------------------------------------------ layout

    private View buildContentView() {
        FrameLayout frame = new FrameLayout(this);
        ambient = new AmbientView(this);
        frame.addView(ambient, new FrameLayout.LayoutParams(-1, -1));

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        scroll.setVerticalScrollBarEnabled(false);
        scroll.setOverScrollMode(View.OVER_SCROLL_NEVER);
        frame.addView(scroll, new FrameLayout.LayoutParams(-1, -1));

        FrameLayout center = new FrameLayout(this);
        scroll.addView(center, new ViewGroup.LayoutParams(-1, -2));

        MaxWidthLinearLayout col = new MaxWidthLinearLayout(this, 1040);
        col.setPadding(dp(32), dp(30), dp(32), dp(32));
        center.addView(col, new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER_HORIZONTAL));

        col.addView(buildHeader(), matchWrap(0));
        col.addView(buildChips(), matchWrap(18));

        col.addView(sectionLabel(getString(R.string.section_engine_title), getString(R.string.section_engine_hint)), matchWrap(36));
        col.addView(buildEngineSwitcher(), matchWrap(14));
        col.addView(buildEngineBanner(), matchWrap(12));
        col.addView(buildDetCard(), matchWrap(14));
        col.addView(buildMenuGestureCard(), matchWrap(14));

        col.addView(sectionLabel(getString(R.string.section_mm_title), getString(R.string.section_mm_hint)), matchWrap(36));
        col.addView(buildMultimodalCard(), matchWrap(14));
        col.addView(buildHandExtCard(), matchWrap(14));

        col.addView(sectionLabel(getString(R.string.section_maint_title), getString(R.string.section_maint_hint)), matchWrap(36));
        col.addView(buildMaintenanceCard(), matchWrap(14));
        col.addView(buildLogCard(), matchWrap(14));

        TextView footer = Ui.text(this, getString(R.string.footer_text), 12.5f, Ui.TEXT_3, Ui.REGULAR);
        footer.setGravity(Gravity.CENTER);
        footer.setLetterSpacing(0.04f);
        col.addView(footer, matchWrap(30));
        return frame;
    }

    private View buildHeader() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);

        FrameLayout logo = new FrameLayout(this);
        logo.setBackground(Ui.rounded(Ui.SURFACE, Ui.alpha(Ui.ACCENT, 0x48), dpf(16), Math.max(1, dp(1))));
        ImageView iv = new ImageView(this);
        iv.setImageDrawable(new Glyph(Glyph.HAND_ORBIT, dp(34), Ui.TEXT_1, Ui.ACCENT));
        logo.addView(iv, new FrameLayout.LayoutParams(dp(34), dp(34), Gravity.CENTER));
        row.addView(logo, new LinearLayout.LayoutParams(dp(54), dp(54)));

        LinearLayout titles = new LinearLayout(this);
        titles.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(0, -2, 1f);
        tlp.leftMargin = dp(16);
        row.addView(titles, tlp);
        TextView title = Ui.text(this, getString(R.string.app_name), 27, Ui.TEXT_1, Ui.SERIF);
        title.setSingleLine(true);
        title.setEllipsize(TextUtils.TruncateAt.END);
        titles.addView(title);
        TextView sub = Ui.text(this, getString(R.string.header_subtitle), 14, Ui.TEXT_2, Ui.REGULAR);
        sub.setSingleLine(true);
        sub.setEllipsize(TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(-2, -2);
        slp.topMargin = dp(2);
        titles.addView(sub, slp);

        headerPill = new LinearLayout(this);
        headerPill.setOrientation(LinearLayout.HORIZONTAL);
        headerPill.setGravity(Gravity.CENTER_VERTICAL);
        headerPill.setMinimumHeight(dp(44));
        headerPill.setPadding(dp(12), dp(8), dp(16), dp(8));
        headerDot = new StatusDot(this, 18);
        headerPill.addView(headerDot);
        headerState = Ui.text(this, "", 15, Ui.TEXT_1, Ui.MEDIUM);
        headerState.setSingleLine(true);
        LinearLayout.LayoutParams hsl = new LinearLayout.LayoutParams(-2, -2);
        hsl.leftMargin = dp(7);
        headerPill.addView(headerState, hsl);
        LinearLayout.LayoutParams hplp = new LinearLayout.LayoutParams(-2, -2);
        hplp.leftMargin = dp(12);
        row.addView(headerPill, hplp);

        btnRefresh = new ActionButton(this, Glyph.REFRESH, getString(R.string.btn_refresh), ActionButton.SECONDARY);
        btnRefresh.setOnClickListener(v -> refreshStatus(true));
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(-2, -2);
        blp.leftMargin = dp(10);
        row.addView(btnRefresh, blp);
        return row;
    }

    private View buildChips() {
        FlowLayout flow = new FlowLayout(this, 8, 8);
        chipPid = new Pill(this, true, true);
        chipRuntime = new Pill(this, false, true);
        chipInput = new Pill(this, false, true);
        chipCtrl = new Pill(this, false, true);
        chipLib = new Pill(this, false, true);
        flow.addView(chipPid);
        flow.addView(chipRuntime);
        flow.addView(chipInput);
        flow.addView(chipCtrl);
        flow.addView(chipLib);
        chipCtrl.setVisibility(View.GONE);
        return flow;
    }

    private View buildEngineSwitcher() {
        ResponsiveRow row = new ResponsiveRow(this, 560, 14, 1f, 1f);
        optQuest = new EngineOption(this, Glyph.HAND,
                getString(R.string.engine_quest_title),
                getString(R.string.engine_quest_sub),
                getString(R.string.engine_quest_foot));
        optStock = new EngineOption(this, Glyph.CHIP,
                getString(R.string.engine_stock_title),
                getString(R.string.engine_stock_sub),
                getString(R.string.engine_stock_foot));
        optQuest.setOnClickListener(v -> onEngineClicked(true));
        optStock.setOnClickListener(v -> onEngineClicked(false));
        row.addView(optQuest, new LinearLayout.LayoutParams(-1, -1));
        row.addView(optStock, new LinearLayout.LayoutParams(-1, -1));
        return row;
    }

    private View buildEngineBanner() {
        engineBanner = new LinearLayout(this);
        engineBanner.setOrientation(LinearLayout.HORIZONTAL);
        engineBanner.setGravity(Gravity.CENTER_VERTICAL);
        engineBanner.setPadding(dp(16), dp(13), dp(18), dp(13));
        ImageView iv = new ImageView(this);
        iv.setImageDrawable(new Glyph(Glyph.PULSE, dp(20), Ui.AMBER));
        engineBanner.addView(iv, new LinearLayout.LayoutParams(dp(20), dp(20)));
        engineBannerText = Ui.text(this, "", 14.5f, Ui.TEXT_1, Ui.REGULAR);
        engineBannerText.setLineSpacing(dpf(2), 1f);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, -2, 1f);
        lp.leftMargin = dp(12);
        engineBanner.addView(engineBannerText, lp);
        engineBanner.setVisibility(View.GONE);
        return engineBanner;
    }

    private View buildDetCard() {
        LinearLayout card = card();
        detMeta = Ui.text(this, "", 12.5f, Ui.TEXT_3, Ui.MONO);
        card.addView(cardHeader(Glyph.GAUGE, getString(R.string.det_title), detMeta, null), matchWrap(0));

        detDesc = Ui.text(this, "", 14, Ui.TEXT_2, Ui.REGULAR);
        detDesc.setLineSpacing(dpf(3), 1f);
        detDesc.setMinLines(2);
        card.addView(detDesc, matchWrap(14));

        detControl = new SegmentedControl(this,
                new String[]{"1", "2", "3", "4", "5", "6"},
                new String[]{
                        getString(R.string.det_seg_1),
                        getString(R.string.det_seg_2),
                        getString(R.string.det_seg_3),
                        getString(R.string.det_seg_4),
                        getString(R.string.det_seg_5),
                        getString(R.string.det_seg_6)
                },
                this::onDetSegmentClicked);
        card.addView(detControl, matchWrap(16));
        return card;
    }

    private View buildMenuGestureCard() {
        LinearLayout card = card();
        menuGestureMeta = Ui.text(this, "", 12.5f, Ui.TEXT_3, Ui.MONO);
        card.addView(cardHeader(Glyph.HAND, getString(R.string.menu_gesture_title), menuGestureMeta, null), matchWrap(0));

        menuGestureDesc = Ui.text(this, "", 14, Ui.TEXT_2, Ui.REGULAR);
        menuGestureDesc.setLineSpacing(dpf(3), 1f);
        menuGestureDesc.setMinLines(2);
        card.addView(menuGestureDesc, matchWrap(14));

        menuGestureControl = new SegmentedControl(this,
                new String[]{
                        getString(R.string.menu_gesture_seg_pico),
                        getString(R.string.menu_gesture_seg_quest),
                        getString(R.string.menu_gesture_seg_off)
                },
                new String[]{
                        getString(R.string.menu_gesture_sub_pico),
                        getString(R.string.menu_gesture_sub_quest),
                        getString(R.string.menu_gesture_sub_off)
                },
                this::onMenuGestureSegmentClicked);
        card.addView(menuGestureControl, matchWrap(16));
        return card;
    }

    private View buildMultimodalCard() {
        LinearLayout card = card();
        mmMeta = Ui.text(this, "", 12.5f, Ui.TEXT_3, Ui.MONO);
        mmBadge = new Pill(this, false, false);
        card.addView(cardHeader(Glyph.LAYERS, getString(R.string.mm_title), mmMeta, mmBadge), matchWrap(0));

        card.addView(Ui.divider(this), hairline(18));
        mmEnableRow = new ToggleRow(this,
                getString(R.string.mm_toggle_title),
                getString(R.string.mm_toggle_desc),
                on -> onMmToggle(MailboxClient.ACTION_SET_MM_ENABLE, on, mmEnableRow,
                        getString(R.string.toast_mm_on),
                        getString(R.string.toast_mm_off)));
        card.addView(mmEnableRow, bleed(6));

        card.addView(Ui.divider(this), hairline(6));
        mmSuppressRow = new ToggleRow(this,
                getString(R.string.mm_suppress_title),
                getString(R.string.mm_suppress_desc),
                on -> onMmToggle(MailboxClient.ACTION_SET_MM_SUPPRESS, on, mmSuppressRow,
                        getString(R.string.toast_suppress_on),
                        getString(R.string.toast_suppress_off)));
        card.addView(mmSuppressRow, bleed(6));

        card.addView(Ui.divider(this), hairline(6));
        LinearLayout cmHead = new LinearLayout(this);
        cmHead.setOrientation(LinearLayout.HORIZONTAL);
        cmHead.setGravity(Gravity.CENTER_VERTICAL);
        cmHead.addView(Ui.text(this, getString(R.string.mm_cm_title), 16, Ui.TEXT_1, Ui.MEDIUM),
                new LinearLayout.LayoutParams(0, -2, 1f));
        mmCmMeta = Ui.text(this, "", 12.5f, Ui.TEXT_3, Ui.MONO);
        cmHead.addView(mmCmMeta);
        card.addView(cmHead, matchWrap(18));
        TextView cmDesc = Ui.text(this, getString(R.string.mm_cm_desc),
                13.5f, Ui.TEXT_2, Ui.REGULAR);
        card.addView(cmDesc, matchWrap(3));
        mmCmControl = new SegmentedControl(this,
                new String[]{"10 cm", "13 cm", "16 cm", "20 cm"}, null,
                this::onMmCmSegmentClicked);
        card.addView(mmCmControl, matchWrap(14));
        return card;
    }

    private View buildHandExtCard() {
        LinearLayout card = card();
        handExtMeta = Ui.text(this, "", 12.5f, Ui.TEXT_3, Ui.MONO);
        handExtBadge = new Pill(this, false, false);
        card.addView(cardHeader(Glyph.HAND_ORBIT, getString(R.string.hand_ext_title), handExtMeta, handExtBadge), matchWrap(0));

        card.addView(Ui.divider(this), hairline(18));
        handExtEnableRow = new ToggleRow(this,
                getString(R.string.hand_ext_toggle_title),
                getString(R.string.hand_ext_toggle_desc),
                on -> onMmToggle(MailboxClient.ACTION_SET_HAND_EXT_ENABLE, on, handExtEnableRow,
                        getString(R.string.toast_hand_ext_on),
                        getString(R.string.toast_hand_ext_off)));
        card.addView(handExtEnableRow, bleed(6));

        card.addView(Ui.divider(this), hairline(6));
        card.addView(Ui.text(this, getString(R.string.hand_ext_dom_title), 16, Ui.TEXT_1, Ui.MEDIUM), matchWrap(18));
        TextView domDesc = Ui.text(this, getString(R.string.hand_ext_dom_desc), 13.5f, Ui.TEXT_2, Ui.REGULAR);
        card.addView(domDesc, matchWrap(3));
        dominantHandControl = new SegmentedControl(this,
                new String[]{
                        getString(R.string.hand_ext_dom_auto),
                        getString(R.string.hand_ext_dom_right),
                        getString(R.string.hand_ext_dom_left)
                },
                null,
                this::onDominantHandSegmentClicked);
        card.addView(dominantHandControl, matchWrap(14));

        card.addView(Ui.divider(this), hairline(18));
        btnVrTest = new ActionButton(this, Glyph.HAND, getString(R.string.hand_ext_test_btn), ActionButton.PRIMARY);
        btnVrTest.setOnClickListener(v -> onLaunchVrTestClicked());
        card.addView(maintenanceRow(Glyph.HAND, Ui.ACCENT,
                getString(R.string.hand_ext_test_title),
                getString(R.string.hand_ext_test_desc),
                null, btnVrTest), matchWrap(4));
        return card;
    }

    private View buildMaintenanceCard() {
        LinearLayout card = card();
        card.setPadding(dp(22), dp(10), dp(22), dp(10));

        resetMeta = Ui.text(this, getString(R.string.maint_reset_never), 12.5f, Ui.TEXT_3, Ui.MONO);
        btnReset = new ActionButton(this, Glyph.CALIBRATE, getString(R.string.maint_reset_btn), ActionButton.SECONDARY);
        btnReset.setOnClickListener(v -> onResetClicked());
        card.addView(maintenanceRow(Glyph.CALIBRATE, Ui.NEUTRAL,
                getString(R.string.maint_reset_title),
                getString(R.string.maint_reset_desc),
                resetMeta, btnReset), matchWrap(0));

        card.addView(Ui.divider(this), hairline(0));
        retryMeta = Ui.text(this, getString(R.string.maint_retry_never), 12.5f, Ui.TEXT_3, Ui.MONO);
        btnRetry = new ActionButton(this, Glyph.RETRY, getString(R.string.maint_retry_btn), ActionButton.SECONDARY);
        btnRetry.setOnClickListener(v -> onRetryClicked());
        card.addView(maintenanceRow(Glyph.RETRY, Ui.NEUTRAL,
                getString(R.string.maint_retry_title),
                getString(R.string.maint_retry_desc),
                retryMeta, btnRetry), matchWrap(0));

        card.addView(Ui.divider(this), hairline(0));
        btnRestart = new ActionButton(this, Glyph.POWER, getString(R.string.maint_restart_btn), ActionButton.DANGER);
        btnRestart.setOnClickListener(v -> showRestartConfirmDialog());
        card.addView(maintenanceRow(Glyph.POWER, Ui.DANGER,
                getString(R.string.maint_restart_title),
                getString(R.string.maint_restart_desc),
                null, btnRestart), matchWrap(0));
        return card;
    }

    private View maintenanceRow(int glyph, int tone, String title, String desc, TextView meta, ActionButton button) {
        ResponsiveRow row = new ResponsiveRow(this, 560, 14, 1f, 0f);
        row.setPadding(0, dp(14), 0, dp(14));

        LinearLayout info = new LinearLayout(this);
        info.setOrientation(LinearLayout.HORIZONTAL);
        info.setGravity(Gravity.CENTER_VERTICAL);
        info.addView(iconTile(glyph, tone, 40, 20));
        LinearLayout text = new LinearLayout(this);
        text.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(0, -2, 1f);
        tlp.leftMargin = dp(14);
        info.addView(text, tlp);
        text.addView(Ui.text(this, title, 16, Ui.TEXT_1, Ui.MEDIUM));
        TextView d = Ui.text(this, desc, 13.5f, Ui.TEXT_2, Ui.REGULAR);
        d.setLineSpacing(dpf(2), 1f);
        text.addView(d, matchWrap(2));
        if (meta != null) {
            meta.setSingleLine(true);
            meta.setEllipsize(TextUtils.TruncateAt.END);
            text.addView(meta, matchWrap(4));
        }
        row.addView(info, new LinearLayout.LayoutParams(-1, -2));

        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(-2, -2);
        blp.gravity = Gravity.CENTER_VERTICAL;
        button.setMinimumWidth(dp(132));
        row.addView(button, blp);
        return row;
    }

    private View buildLogCard() {
        LinearLayout card = card();

        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        card.addView(head, matchWrap(0));

        LinearLayout titleBlock = cardHeader(Glyph.TERMINAL, getString(R.string.log_title),
                Ui.text(this, getString(R.string.log_subtitle), 12.5f, Ui.TEXT_3, Ui.MONO), null);
        head.addView(titleBlock, new LinearLayout.LayoutParams(0, -2, 1f));

        LinearLayout state = new LinearLayout(this);
        state.setOrientation(LinearLayout.HORIZONTAL);
        state.setGravity(Gravity.CENTER_VERTICAL);
        logDot = new StatusDot(this, 14);
        state.addView(logDot);
        logState = Ui.text(this, "", 12.5f, Ui.TEXT_3, Ui.MONO);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(-2, -2);
        slp.leftMargin = dp(4);
        state.addView(logState, slp);
        LinearLayout.LayoutParams stateLp = new LinearLayout.LayoutParams(-2, -2);
        stateLp.leftMargin = dp(12);
        head.addView(state, stateLp);

        logList = new LinearLayout(this);
        logList.setOrientation(LinearLayout.VERTICAL);
        logList.setPadding(dp(16), dp(10), dp(16), dp(10));
        logList.setMinimumHeight(dp(132));
        logList.setBackground(Ui.rounded(Ui.INSET, Ui.INSET_STROKE, dpf(12), Math.max(1, dp(1))));
        card.addView(logList, matchWrap(16));
        return card;
    }

    private LinearLayout card() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(22), dp(20), dp(22), dp(22));
        card.setBackground(Ui.card(this));
        return card;
    }

    private LinearLayout cardHeader(int glyph, String title, TextView meta, View trailing) {
        LinearLayout head = new LinearLayout(this);
        head.setOrientation(LinearLayout.HORIZONTAL);
        head.setGravity(Gravity.CENTER_VERTICAL);
        head.addView(iconTile(glyph, Ui.NEUTRAL, 40, 20));
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, -2, 1f);
        lp.leftMargin = dp(14);
        head.addView(col, lp);
        col.addView(Ui.text(this, title, 17, Ui.TEXT_1, Ui.MEDIUM));
        meta.setSingleLine(true);
        meta.setEllipsize(TextUtils.TruncateAt.END);
        col.addView(meta, matchWrap(2));
        if (trailing != null) {
            LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(-2, -2);
            tlp.leftMargin = dp(12);
            head.addView(trailing, tlp);
        }
        return head;
    }

    private View iconTile(int glyph, int tone, int sizeDp, int iconDp) {
        FrameLayout tile = new FrameLayout(this);
        boolean neutral = tone == Ui.NEUTRAL;
        tile.setBackground(neutral
                ? Ui.rounded(Ui.INSET, Ui.INSET_STROKE, dpf(sizeDp * 0.3f), Math.max(1, dp(1)))
                : Ui.tile(this, tone, sizeDp * 0.3f));
        ImageView iv = new ImageView(this);
        iv.setImageDrawable(new Glyph(glyph, dp(iconDp),
                neutral ? Ui.TEXT_2 : Ui.soft(tone, 0.25f),
                neutral ? Ui.ACCENT : tone));
        tile.addView(iv, new FrameLayout.LayoutParams(dp(iconDp), dp(iconDp), Gravity.CENTER));
        tile.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        return tile;
    }

    private View sectionLabel(String title, String hint) {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(4), 0, dp(4), 0);
        col.addView(Ui.text(this, title, 22, Ui.TEXT_1, Ui.SERIF));
        if (hint != null) {
            TextView h = Ui.text(this, hint, 13, Ui.TEXT_3, Ui.REGULAR);
            h.setSingleLine(true);
            h.setEllipsize(TextUtils.TruncateAt.END);
            col.addView(h, matchWrap(3));
        }
        return col;
    }

    // ----------------------------------------------------------------- actions

    private void onEngineClicked(boolean wantQuest) {
        if (restartingService) {
            return;
        }
        StatusSnapshot s = last;
        boolean fresh = s != null && s.serviceAlive && s.runtimeFresh;
        boolean stockWarmReady = s != null && s.serviceAlive && s.runtimeFresh && "1".equals(s.stockReady);
        if (busy) {
            if (!wantQuest && s != null && s.daemonReachable && !s.origLibExists
                    && !stockWarmReady && !(fresh && STOCK.equals(s.activeBackend))) {
                showToast(getString(R.string.toast_stock_backup_missing));
                return;
            }
            // Latest-wins: any rapid engine click immediately supersedes the in-flight switch.
            final boolean cancellingColdLoad = wantQuest && allowQuestCancel;
            allowQuestCancel = false;
            markEnginePending(wantQuest);
            runMailboxAction(MailboxClient.ACTION_SET_ENABLE,
                    wantQuest ? "1" : "0",
                    wantQuest ? QUEST : STOCK,
                    false,
                    cancellingColdLoad
                            ? getString(R.string.toast_cancelled_stock)
                            : getString(wantQuest
                                    ? R.string.toast_switched_quest
                                    : R.string.toast_switched_stock));
            return;
        }
        if (s == null || !s.daemonReachable) {
            refreshStatus(true);
            return;
        }
        boolean stockLoading = fresh && "1".equals(s.stockInitializing);
        boolean stockFailed = fresh && "1".equals(s.stockFailed);
        boolean degraded = fresh && "1".equals(s.questDegraded);
        boolean requestedQuest = !"0".equals(s.enableVal);
        boolean activeQuest = (fresh && !s.activeBackend.isEmpty())
                ? QUEST.equals(s.activeBackend)
                : requestedQuest;
        boolean desiredMatches = s.desiredBackend.isEmpty()
                || (wantQuest ? QUEST.equals(s.desiredBackend) : STOCK.equals(s.desiredBackend));
        if (!wantQuest && stockLoading && !requestedQuest) {
            showToast(getString(R.string.toast_stock_loading_wait));
            return;
        }
        boolean needsRetry = (!wantQuest && stockFailed) || (wantQuest && degraded);
        if (!needsRetry && fresh && desiredMatches
                && wantQuest == activeQuest && wantQuest == requestedQuest && !stockLoading) {
            showToast(getString(wantQuest ? R.string.toast_already_quest : R.string.toast_already_stock));
            refreshStatusFast();
            return;
        }
        if (!wantQuest && s.daemonReachable && !s.origLibExists
                && !stockWarmReady && !(fresh && STOCK.equals(s.activeBackend))) {
            showToast(getString(R.string.toast_stock_backup_missing));
            return;
        }
        final String nextVal = wantQuest ? "1" : "0";
        final String expectedBackend = wantQuest ? QUEST : STOCK;
        markEnginePending(wantQuest);
        runMailboxAction(MailboxClient.ACTION_SET_ENABLE, nextVal, expectedBackend, needsRetry,
                getString(wantQuest
                        ? R.string.toast_switched_quest
                        : R.string.toast_switched_stock));
    }

    private void onDetSegmentClicked(int index) {
        if (busy) return;
        final String nextVal = String.valueOf(index + 1);
        String cur = last.detIntervalVal.isEmpty() ? "3" : last.detIntervalVal;
        if (last.daemonReachable && nextVal.equals(cur)) {
            return;
        }
        detControl.setSelectedIndex(index);
        runMailboxAction(MailboxClient.ACTION_SET_DET_INTERVAL, nextVal, null, false,
                "1".equals(nextVal)
                        ? getString(R.string.toast_det_every_frame)
                        : getString(R.string.toast_det_every_n, nextVal));
    }

    private void onMenuGestureSegmentClicked(int index) {
        if (busy) return;
        final String nextVal = MENU_GESTURE_VALUES[index];
        String cur = normalizeMenuGesture(last.menuGestureVal);
        if (last.daemonReachable && nextVal.equals(cur)) {
            return;
        }
        menuGestureControl.setSelectedIndex(index);
        String toast = "quest".equals(nextVal) ? getString(R.string.toast_menu_gesture_quest)
                : "off".equals(nextVal) ? getString(R.string.toast_menu_gesture_off)
                : getString(R.string.toast_menu_gesture_pico);
        runMailboxAction(MailboxClient.ACTION_SET_MENU_GESTURE, nextVal, null, false, toast);
    }

    private static String normalizeMenuGesture(String raw) {
        if (raw == null) return "pico";
        String s = raw.trim().toLowerCase(Locale.US);
        if (s.isEmpty() || "pico".equals(s) || "0".equals(s)) return "pico";
        if ("quest".equals(s) || "1".equals(s)) return "quest";
        if ("off".equals(s) || "2".equals(s)) return "off";
        return s;
    }

    private String menuGestureLabel(String norm) {
        if ("quest".equals(norm)) return getString(R.string.menu_gesture_seg_quest);
        if ("off".equals(norm)) return getString(R.string.menu_gesture_seg_off);
        if ("pico".equals(norm)) return getString(R.string.menu_gesture_seg_pico);
        return norm;
    }

    private void onMmToggle(String action, boolean wantOn, ToggleRow row, String onToast, String offToast) {
        if (busy) return;
        if (!last.daemonReachable) {
            refreshStatus(true);
            return;
        }
        row.setChecked(wantOn, true);
        runMailboxAction(action, wantOn ? "1" : "0", null, false, wantOn ? onToast : offToast);
    }

    private void onMmCmSegmentClicked(int index) {
        if (busy) return;
        final String nextVal = CM_VALUES[index];
        String cur = last.mmSuppressCmVal.isEmpty() ? "13" : last.mmSuppressCmVal;
        if (last.daemonReachable && nextVal.equals(cur)) {
            return;
        }
        mmCmControl.setSelectedIndex(index);
        runMailboxAction(MailboxClient.ACTION_SET_MM_SUPPRESS_CM, nextVal, null, false,
                getString(R.string.toast_cm_set, nextVal));
    }

    private static String normalizeDominantHand(String raw) {
        if (raw == null) return "auto";
        String s = raw.trim().toLowerCase(Locale.US);
        if ("left".equals(s) || "0".equals(s)) return "left";
        if ("right".equals(s) || "1".equals(s)) return "right";
        return "auto";
    }

    private void onDominantHandSegmentClicked(int index) {
        if (busy) return;
        final String nextVal = DOM_VALUES[index];
        String cur = normalizeDominantHand(last.dominantHandVal);
        if (last.daemonReachable && nextVal.equals(cur)) {
            return;
        }
        dominantHandControl.setSelectedIndex(index);
        String label = "left".equals(nextVal) ? getString(R.string.hand_ext_dom_left)
                : "right".equals(nextVal) ? getString(R.string.hand_ext_dom_right)
                : getString(R.string.hand_ext_dom_auto);
        runMailboxAction(MailboxClient.ACTION_SET_DOMINANT_HAND, nextVal, null, false,
                getString(R.string.toast_dom_set, label));
    }

    private void onLaunchVrTestClicked() {
        try {
            Intent intent = new Intent(this, HandTestActivity.class);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            startActivity(intent);
        } catch (Exception e) {
            showToast(getString(R.string.toast_vr_test_failed, String.valueOf(e.getMessage())));
        }
    }

    private void onResetClicked() {
        if (busy) return;
        String tok = nextActionToken();
        resetMeta.setText(getString(R.string.meta_reset_submitted));
        runMailboxAction(MailboxClient.ACTION_RESET_CALIB, tok, null, false,
                getString(R.string.toast_reset_ok));
    }

    private void onRetryClicked() {
        if (busy) return;
        String tok = nextActionToken();
        retryMeta.setText(getString(R.string.meta_retry_submitted));
        runMailboxAction(MailboxClient.ACTION_RETRY_BACKEND, tok, null, false,
                getString(R.string.toast_retry_ok));
    }

    private void showRestartConfirmDialog() {
        if (busy) return;
        new ConfirmDialog(this,
                getString(R.string.dialog_restart_title),
                getString(R.string.dialog_restart_msg),
                getString(R.string.dialog_restart_confirm),
                this::restartTrackingService).show();
    }

    private boolean sleepInterruptible(long totalMs, long opGen) {
        long until = SystemClock.elapsedRealtime() + totalMs;
        while (SystemClock.elapsedRealtime() < until && !destroyed && activeOpGen.get() == opGen) {
            long rem = Math.min(50L, until - SystemClock.elapsedRealtime());
            if (rem <= 0L) break;
            try {
                Thread.sleep(rem);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
                return false;
            }
        }
        return !destroyed && activeOpGen.get() == opGen;
    }

    private void runMailboxAction(final String action,
                                  final String arg,
                                  final String expectedBackend,
                                  final boolean needsRetry,
                                  final String successToast) {
        final long opGen = activeOpGen.incrementAndGet();
        allowQuestCancel = false;
        setControlsEnabled(false, expectedBackend != null);
        executor.execute(() -> {
            if (destroyed || activeOpGen.get() != opGen) return;

            StatusSnapshot preSnap = mailbox.readStatusFast();
            if (destroyed || activeOpGen.get() != opGen) return;
            final boolean expectGenAdvance = expectedBackend != null
                    && preSnap.serviceAlive && preSnap.runtimeFresh
                    && !expectedBackend.equals(preSnap.activeBackend);
            final long preGen = (preSnap.serviceAlive && preSnap.runtimeFresh) ? preSnap.switchGen : -1L;
            final String prePid = (preSnap.serviceAlive && preSnap.runtimeFresh) ? preSnap.servicePid : "";
            final String preStart = (preSnap.serviceAlive && preSnap.runtimeFresh) ? preSnap.serviceStartTime : "";

            // Derive retry necessity from live preSnap so rapid superseding clicks never drop a required retry.
            final boolean dynamicNeedsRetry = needsRetry || (expectedBackend != null
                    && preSnap.serviceAlive && preSnap.runtimeFresh
                    && ((STOCK.equals(expectedBackend) && "1".equals(preSnap.stockFailed))
                        || (QUEST.equals(expectedBackend) && "1".equals(preSnap.questDegraded))));
            if (dynamicNeedsRetry) {
                String retryTok = nextActionToken();
                MailboxClient.Reply retryRes = mailbox.send(
                        MailboxClient.ACTION_RETRY_BACKEND, retryTok, 4000L);
                if (destroyed || activeOpGen.get() != opGen) return;
                if (retryRes.exitCode != 0) {
                    StatusSnapshot errSnap = mailbox.readStatusFast();
                    if (destroyed || activeOpGen.get() != opGen) return;
                    postUi(() -> {
                        if (activeOpGen.get() != opGen) return;
                        setControlsEnabled(true);
                        applySnapshot(errSnap);
                        scheduleAutoSync();
                        String err = retryRes.body.trim();
                        showToast(getString(R.string.toast_retry_failed, retryRes.exitCode,
                                err.isEmpty() ? "" : ": " + err));
                    });
                    return;
                }
            }

            MailboxClient.Reply res = mailbox.send(action, arg, 4000L);
            if (destroyed || activeOpGen.get() != opGen) return;

            StatusSnapshot snap = (res.exitCode == 0)
                    ? MailboxClient.parseStatus(res.body)
                    : mailbox.readStatusFast();

            // Poll for live runtime acknowledgment on engine switch (fast 60 ms status_poll, no logcat stall).
            if (res.exitCode == 0 && expectedBackend != null && snap.serviceAlive) {
                if (!expectGenAdvance && isSwitchAcked(snap, expectedBackend, arg, false, preGen, prePid, preStart)) {
                    // Brief settle guard when superseding/cancelling back to the active backend so a
                    // buffered frame from the superseded flip cannot silently invert the runtime.
                    if (!sleepInterruptible(140L, opGen)) {
                        return;
                    }
                    snap = mailbox.readStatusFast();
                    if (destroyed || activeOpGen.get() != opGen) return;
                }
                if (!isSwitchAcked(snap, expectedBackend, arg, expectGenAdvance, preGen, prePid, preStart)) {
                    final boolean waitingStockColdInit = STOCK.equals(expectedBackend)
                            && (!snap.runtimeFresh
                                || (!"1".equals(snap.stockReady) && !"1".equals(snap.stockFailed)));
                    final long pollBudgetMs = waitingStockColdInit ? 12_000L : 3_000L;
                    final long pollIntervalMs = waitingStockColdInit ? 150L : 60L;
                    final long deadlineMs = SystemClock.elapsedRealtime() + pollBudgetMs;

                    if (waitingStockColdInit) {
                        final StatusSnapshot initSnap = snap;
                        allowQuestCancel = true;
                        postUi(() -> {
                            if (activeOpGen.get() != opGen) return;
                            applySnapshot(initSnap);
                            showColdLoading(initSnap);
                            optQuest.setEnabled(true);
                            optQuest.setAlpha(1f);
                            engineBannerText.setText(getString(R.string.banner_cold_loading_cancel));
                            showToast(getString(R.string.toast_stock_loading_start));
                        });
                    }

                    while (SystemClock.elapsedRealtime() < deadlineMs
                            && !isSwitchAcked(snap, expectedBackend, arg, expectGenAdvance, preGen, prePid, preStart)
                            && !destroyed
                            && activeOpGen.get() == opGen) {
                        if (STOCK.equals(expectedBackend) && snap.runtimeFresh && "1".equals(snap.stockFailed)) {
                            break;
                        }
                        if (!sleepInterruptible(pollIntervalMs, opGen)) {
                            return;
                        }
                        snap = mailbox.readStatusFast();
                        if (activeOpGen.get() != opGen) return;
                        if (!snap.serviceAlive) break;
                        if (waitingStockColdInit
                                && !isSwitchAcked(snap, expectedBackend, arg, expectGenAdvance, preGen, prePid, preStart)
                                && !(snap.runtimeFresh && "1".equals(snap.stockFailed))) {
                            final StatusSnapshot progressSnap = snap;
                            postUi(() -> {
                                if (activeOpGen.get() != opGen) return;
                                updatePills(progressSnap);
                                optStock.setReadiness(getString(R.string.card_cold_loading), Ui.AMBER, true);
                            });
                        }
                    }
                }
            }

            // Poll briefly for reset_calib / retry_backend runtime acknowledgment (last_*_applied == arg).
            final boolean isReset = MailboxClient.ACTION_RESET_CALIB.equals(action);
            final boolean isRetry = MailboxClient.ACTION_RETRY_BACKEND.equals(action);
            boolean tokenAcked = true;
            if (res.exitCode == 0 && (isReset || isRetry)) {
                tokenAcked = isTokenAcked(snap, arg, isRetry);
                if (!tokenAcked && snap.serviceAlive) {
                    final long deadlineMs = SystemClock.elapsedRealtime() + 2000L;
                    while (SystemClock.elapsedRealtime() < deadlineMs
                            && !tokenAcked
                            && !destroyed
                            && activeOpGen.get() == opGen) {
                        if (!sleepInterruptible(60L, opGen)) {
                            return;
                        }
                        snap = mailbox.readStatusFast();
                        if (activeOpGen.get() != opGen) return;
                        tokenAcked = isTokenAcked(snap, arg, isRetry);
                    }
                }
            }

            if (destroyed || activeOpGen.get() != opGen) return;

            // Fetch ONE full status snapshot (including latest QuestHandTracking log lines) on settle.
            if (res.exitCode == 0) {
                StatusSnapshot fullSnap = mailbox.readStatus();
                if (destroyed || activeOpGen.get() != opGen) return;
                if (fullSnap.daemonReachable) {
                    snap = fullSnap;
                }
            }

            final StatusSnapshot finalSnap = snap;
            final boolean finalTokenAcked = !(isReset || isRetry) || isTokenAcked(finalSnap, arg, isRetry);
            final boolean acked = expectedBackend != null
                    ? isSwitchAcked(finalSnap, expectedBackend, arg, expectGenAdvance, preGen, prePid, preStart)
                    : finalTokenAcked;
            allowQuestCancel = false;
            postUi(() -> {
                if (activeOpGen.get() != opGen) return;
                setControlsEnabled(true);
                applySnapshot(finalSnap);
                scheduleAutoSync();
                if (isReset || isRetry) {
                    TextView meta = isReset ? resetMeta : retryMeta;
                    String verb = getString(isReset ? R.string.verb_reset : R.string.verb_retry);
                    if (res.exitCode == 0 && acked) {
                        meta.setText(getString(R.string.meta_action_done, verb, clock.format(new Date())));
                    } else if (res.exitCode == 0 && (!finalSnap.serviceAlive || "STOPPED".equals(finalSnap.runtimeState))) {
                        meta.setText(getString(R.string.meta_action_stopped, verb));
                    } else if (res.exitCode == 0 && isRetry && finalSnap.runtimeFresh && "0".equals(finalSnap.questReady)) {
                        meta.setText(getString(R.string.meta_retry_need_restart));
                    } else if (res.exitCode == 0) {
                        meta.setText(getString(R.string.meta_action_pending, verb));
                    } else {
                        meta.setText(getString(R.string.meta_action_failed, verb));
                    }
                }
                if (res.exitCode != 0) {
                    String err = res.body.trim();
                    showToast(getString(R.string.toast_action_failed, res.exitCode,
                            err.isEmpty() ? "" : ": " + err));
                } else if (!acked) {
                    if (isReset || isRetry) {
                        String verb = getString(isReset ? R.string.verb_reset : R.string.verb_retry);
                        if (!finalSnap.serviceAlive || "STOPPED".equals(finalSnap.runtimeState)) {
                            showToast(getString(R.string.toast_ht_off_unacked, verb));
                        } else if (isRetry && finalSnap.runtimeFresh && "0".equals(finalSnap.questReady)) {
                            showToast(getString(R.string.toast_quest_init_failed));
                        } else {
                            showToast(getString(R.string.toast_token_pending, verb));
                        }
                    } else if (!finalSnap.serviceAlive || "STOPPED".equals(finalSnap.runtimeState)) {
                        showToast(getString(R.string.toast_saved_stopped));
                    } else if (!finalSnap.runtimeFresh) {
                        showToast(getString(R.string.toast_saved_unsynced));
                    } else if (STOCK.equals(expectedBackend) && "1".equals(finalSnap.stockFailed)) {
                        showToast(getString(R.string.toast_stock_failed_keep_quest));
                    } else if (STOCK.equals(expectedBackend) && "1".equals(finalSnap.stockInitializing)) {
                        showToast(getString(R.string.toast_stock_still_loading));
                    } else if (QUEST.equals(expectedBackend) && "0".equals(finalSnap.questReady)) {
                        showToast(getString(R.string.toast_quest_init_failed));
                    } else {
                        String cur = finalSnap.activeBackend.isEmpty()
                                ? getString(R.string.status_unreported)
                                : finalSnap.activeBackend;
                        showToast(getString(R.string.toast_saved_waiting, cur));
                    }
                } else {
                    showToast(successToast);
                }
            });
        });
    }

    private static boolean isTokenAcked(StatusSnapshot snap, String token, boolean retry) {
        String applied = retry ? snap.lastRetryApplied : snap.lastResetApplied;
        return snap.daemonReachable
                && snap.serviceAlive
                && snap.runtimeFresh
                && !"STOPPED".equals(snap.runtimeState)
                && token != null
                && token.equals(applied);
    }

    private static boolean isSwitchAcked(StatusSnapshot snap,
                                         String expectedBackend,
                                         String expectedEnableArg,
                                         boolean expectGenAdvance,
                                         long preGen,
                                         String prePid,
                                         String preStart) {
        if (!snap.daemonReachable || !snap.serviceAlive || !snap.runtimeFresh
                || "STOPPED".equals(snap.runtimeState)) {
            return false;
        }
        boolean propOk = "0".equals(expectedEnableArg)
                ? "0".equals(snap.enableVal)
                : !"0".equals(snap.enableVal);
        if (!propOk) {
            return false;
        }
        if (!snap.desiredBackend.isEmpty() && !expectedBackend.equals(snap.desiredBackend)) {
            return false;
        }
        if (!expectedBackend.equals(snap.activeBackend)) {
            return false;
        }
        boolean sameService = !prePid.isEmpty()
                && prePid.equals(snap.servicePid)
                && preStart.equals(snap.serviceStartTime);
        return !expectGenAdvance || !sameService || preGen < 0 || snap.switchGen > preGen;
    }

    private void restartTrackingService() {
        final long opGen = activeOpGen.incrementAndGet();
        allowQuestCancel = false;
        restartingService = true;
        setControlsEnabled(false, false);
        btnRestart.setLabel(getString(R.string.maint_restart_busy));
        setHeaderStatus(getString(R.string.status_restarting), Ui.AMBER, true, true);
        showToast(getString(R.string.toast_restarting));
        executor.execute(() -> {
            if (destroyed || activeOpGen.get() != opGen) return;
            MailboxClient.Reply res = mailbox.send(MailboxClient.ACTION_RESTART_SERVICE, "", 12000L);
            StatusSnapshot snap = (res.exitCode == 0)
                    ? MailboxClient.parseStatus(res.body)
                    : mailbox.readStatus();
            if (res.exitCode == 0) {
                snap.hasLogs = true;
            }
            if (destroyed || activeOpGen.get() != opGen) return;
            postUi(() -> {
                if (activeOpGen.get() != opGen) return;
                restartingService = false;
                btnRestart.setLabel(getString(R.string.maint_restart_btn));
                setControlsEnabled(true);
                applySnapshot(snap);
                scheduleAutoSync();
                if (res.exitCode == 0) {
                    showToast(getString(R.string.toast_restarted));
                    mainHandler.postDelayed(() -> {
                        if (!destroyed && resumed && !busy && !restartingService) {
                            refreshStatus(false);
                        }
                    }, 1500);
                } else {
                    String err = res.body.trim();
                    showToast(getString(R.string.toast_restart_failed, res.exitCode,
                            err.isEmpty() ? "" : ": " + err));
                }
            });
        });
    }

    private void refreshStatus(final boolean notifyToast) {
        if (busy || statusPollInFlight) return;
        statusPollInFlight = true;
        final long expectedGen = activeOpGen.get();
        if (logState != null && notifyToast) {
            setLogState(getString(R.string.log_state_refreshing), Ui.ACCENT, true);
        }
        executor.execute(() -> {
            if (destroyed || activeOpGen.get() != expectedGen) {
                postUi(() -> { statusPollInFlight = false; });
                return;
            }
            StatusSnapshot snap = mailbox.readStatus();
            if (destroyed || activeOpGen.get() != expectedGen) {
                postUi(() -> { statusPollInFlight = false; });
                return;
            }
            postUi(() -> {
                statusPollInFlight = false;
                if (activeOpGen.get() != expectedGen) return;
                applySnapshot(snap);
                if (notifyToast) {
                    showToast(getString(snap.daemonReachable
                            ? R.string.toast_refreshed
                            : R.string.toast_daemon_unreachable));
                }
                scheduleAutoSync();
            });
        });
    }

    private void refreshStatusFast() {
        if (busy || restartingService || statusPollInFlight) return;
        statusPollInFlight = true;
        final long expectedGen = activeOpGen.get();
        executor.execute(() -> {
            if (destroyed || activeOpGen.get() != expectedGen) {
                postUi(() -> { statusPollInFlight = false; });
                return;
            }
            StatusSnapshot snap = mailbox.readStatusFast();
            if (destroyed || activeOpGen.get() != expectedGen) {
                postUi(() -> { statusPollInFlight = false; });
                return;
            }
            postUi(() -> {
                statusPollInFlight = false;
                if (activeOpGen.get() != expectedGen || busy || restartingService) return;
                applySnapshot(snap);
                scheduleAutoSync();
            });
        });
    }

    // ------------------------------------------------------------------ render

    private void markEnginePending(boolean wantQuest) {
        EngineOption target = wantQuest ? optQuest : optStock;
        target.setState(false, getString(R.string.status_switching_ellipsis), Ui.ACCENT,
                getString(R.string.card_wait_runtime), Ui.ACCENT);
        showBanner(Glyph.PULSE, Ui.ACCENT, getString(
                wantQuest ? R.string.banner_switching_quest : R.string.banner_switching_stock));
        setHeaderStatus(getString(R.string.status_switching), Ui.ACCENT, true, true);
    }

    private void showColdLoading(StatusSnapshot s) {
        optQuest.setState(true, getString(R.string.card_running), Ui.SAGE,
                getString(R.string.card_hint_keep_quest), 0);
        optStock.setState(false, getString(R.string.card_cold_loading), Ui.AMBER,
                getString(R.string.card_hint_cold_sec), Ui.AMBER);
        optStock.setReadiness(getString(R.string.card_cold_loading), Ui.AMBER, true);
        showBanner(Glyph.PULSE, Ui.AMBER, getString(R.string.banner_cold_loading));
        setHeaderStatus(getString(R.string.status_switching), Ui.AMBER, true, true);
        ambient.setAccent(Ui.AMBER);
    }

    private void setHeaderStatus(String text, int tone, boolean pulsing, boolean fast) {
        headerDot.setState(tone, pulsing, fast);
        headerState.setText(text);
        boolean neutral = tone == Ui.NEUTRAL;
        headerState.setTextColor(neutral ? Ui.TEXT_2 : Ui.soft(tone, 0.45f));
        headerPill.setBackground(Ui.rounded(neutral ? Ui.INSET : Ui.alpha(tone, 0x14),
                neutral ? Ui.INSET_STROKE : Ui.alpha(tone, 0x40), dpf(22), Math.max(1, dp(1))));
    }

    private void applySnapshot(StatusSnapshot s) {
        if (!s.hasLogs && s.daemonReachable && last != null && last.daemonReachable
                && !last.logLines.isEmpty()
                && s.serviceAlive == last.serviceAlive
                && s.servicePid.equals(last.servicePid)
                && s.serviceStartTime.equals(last.serviceStartTime)) {
            s.logLines.addAll(last.logLines);
        } else if (s.hasLogs && s.daemonReachable) {
            lastLogRefreshClock = clock.format(new Date());
        } else if (!s.hasLogs && (!s.serviceAlive || last == null
                || !s.servicePid.equals(last.servicePid)
                || !s.serviceStartTime.equals(last.serviceStartTime))) {
            lastLogRefreshClock = "";
        }
        last = s;
        updatePills(s);
        renderLogs(s);
        renderMultimodal(s);

        if (!s.daemonReachable) {
            if (s.connecting) {
                setHeaderStatus(getString(R.string.status_connecting), Ui.ACCENT, true, true);
                optQuest.setState(false, getString(R.string.status_reading), Ui.NEUTRAL, "", 0);
                optStock.setState(false, getString(R.string.status_reading), Ui.NEUTRAL, "", 0);
                engineBanner.setVisibility(View.GONE);
                detControl.setSelectedIndex(-1);
                detMeta.setText(getString(R.string.mm_meta_reading));
                detMeta.setTextColor(Ui.TEXT_3);
                detDesc.setText("");
                menuGestureControl.setSelectedIndex(-1);
                menuGestureMeta.setText(getString(R.string.mm_meta_reading));
                menuGestureMeta.setTextColor(Ui.TEXT_3);
                menuGestureDesc.setText("");
                setLogState(getString(R.string.log_state_connecting), Ui.ACCENT, true);
                return;
            }
            setHeaderStatus(getString(R.string.status_disconnected), Ui.AMBER, false, false);
            optQuest.setState(false, getString(R.string.status_unknown), Ui.NEUTRAL,
                    getString(R.string.card_tap_retry), 0);
            optStock.setState(false, getString(R.string.status_unknown), Ui.NEUTRAL,
                    getString(R.string.card_tap_retry), 0);
            showBanner(Glyph.WARN, Ui.AMBER, getString(R.string.banner_daemon_unreachable));
            detControl.setSelectedIndex(-1);
            detMeta.setText(getString(R.string.status_unknown));
            detMeta.setTextColor(Ui.TEXT_3);
            detDesc.setText(getString(R.string.det_desc_disconnected));
            menuGestureControl.setSelectedIndex(-1);
            menuGestureMeta.setText(getString(R.string.status_unknown));
            menuGestureMeta.setTextColor(Ui.TEXT_3);
            menuGestureDesc.setText(getString(R.string.menu_gesture_desc_disconnected));
            ambient.setAccent(Ui.AMBER);
            setLogState(getString(R.string.log_state_disconnected), Ui.AMBER, false);
            return;
        }

        boolean fresh = s.serviceAlive && s.runtimeFresh;
        boolean requestedQuest = !"0".equals(s.enableVal);
        boolean activeQuest = (fresh && !s.activeBackend.isEmpty())
                ? QUEST.equals(s.activeBackend)
                : requestedQuest;
        boolean stockLoading = fresh && "1".equals(s.stockInitializing);
        boolean mismatch = fresh && !s.activeBackend.isEmpty() && (activeQuest != requestedQuest);
        boolean stopped = !s.serviceAlive || (fresh && "STOPPED".equals(s.runtimeState));
        boolean stale = s.serviceAlive && !s.runtimeFresh;
        boolean unreported = fresh && s.activeBackend.isEmpty();
        boolean degraded = fresh && "1".equals(s.questDegraded);
        boolean stockFailed = fresh && "1".equals(s.stockFailed);

        // Header status
        int accent = Ui.ACCENT;
        if (stopped) {
            setHeaderStatus(getString(s.serviceAlive ? R.string.status_ht_off : R.string.status_svc_offline),
                    Ui.NEUTRAL, false, false);
            accent = Ui.AMBER;
        } else if (stale) {
            setHeaderStatus(getString(R.string.status_pending_sync), Ui.AMBER, true, false);
            accent = Ui.AMBER;
        } else if (stockLoading) {
            setHeaderStatus(getString(R.string.status_switching), Ui.AMBER, true, true);
            accent = Ui.AMBER;
        } else if (mismatch || unreported) {
            setHeaderStatus(getString(unreported ? R.string.status_unreported : R.string.status_switching),
                    Ui.AMBER, true, false);
            accent = Ui.AMBER;
        } else {
            setHeaderStatus(getString(activeQuest ? R.string.status_quest_active : R.string.status_stock_active),
                    Ui.SAGE, true, false);
        }
        ambient.setAccent(accent);

        // Engine cards
        String activeHint = stopped
                ? getString(s.serviceAlive ? R.string.card_hint_ht_off : R.string.card_hint_svc_off)
                : stale ? getString(R.string.card_hint_wait_session) : getString(R.string.card_hint_current);
        if (activeQuest) {
            if (stockLoading) {
                showColdLoading(s);
                engineBannerText.setText(getString(R.string.banner_cold_loading_cancel));
            } else {
                optQuest.setState(true,
                        getString(stopped ? R.string.card_stopped
                                : stale ? R.string.card_waiting_active
                                : degraded ? R.string.card_degraded
                                : unreported ? R.string.card_requested_unreported
                                : R.string.card_running),
                        stopped || stale || degraded || unreported ? Ui.AMBER : Ui.SAGE, activeHint, 0);
                boolean stockWarmReady = fresh && "1".equals(s.stockReady);
                String stockHint = (!s.origLibExists && !stockWarmReady)
                        ? getString(R.string.card_hint_stock_missing)
                        : stockFailed
                                ? getString(R.string.card_hint_stock_failed)
                                : getString(R.string.card_hint_switch_stock);
                optStock.setState(false,
                        getString(stockFailed ? R.string.card_load_failed
                                : mismatch ? R.string.card_requested
                                : R.string.card_standby),
                        stockFailed ? Ui.DANGER : mismatch ? Ui.AMBER : Ui.NEUTRAL,
                        stockHint, 0);
            }
        } else {
            optStock.setState(true,
                    getString(stopped ? R.string.card_stopped
                            : stale ? R.string.card_waiting_active
                            : unreported ? R.string.card_requested_unreported
                            : R.string.card_running),
                    stopped || stale || unreported ? Ui.AMBER : Ui.SAGE, activeHint, 0);
            optQuest.setState(false,
                    getString(degraded ? R.string.card_degraded
                            : mismatch ? R.string.card_requested
                            : R.string.card_standby),
                    degraded || mismatch ? Ui.AMBER : Ui.NEUTRAL,
                    getString(degraded ? R.string.card_hint_quest_degraded : R.string.card_hint_switch_quest), 0);
        }

        if (!stockLoading) {
            if (!s.serviceAlive) {
                showBanner(Glyph.WARN, Ui.AMBER, getString(R.string.banner_svc_offline));
            } else if (stopped) {
                showBanner(Glyph.WARN, Ui.AMBER, getString(R.string.banner_ht_stopped));
            } else if (stale) {
                showBanner(Glyph.WARN, Ui.AMBER, getString(R.string.banner_stale));
            } else if (degraded) {
                showBanner(Glyph.WARN, Ui.AMBER, getString(R.string.banner_degraded));
            } else if (stockFailed && activeQuest) {
                showBanner(Glyph.WARN, Ui.DANGER, getString(R.string.banner_stock_failed));
            } else if (mismatch) {
                showBanner(Glyph.PULSE, Ui.AMBER, getString(R.string.banner_mismatch));
            } else if (!s.origLibExists) {
                showBanner(Glyph.WARN, Ui.AMBER, getString(R.string.banner_orig_missing));
            } else {
                engineBanner.setVisibility(View.GONE);
            }
        }

        // Detection interval
        String want = s.detIntervalVal.isEmpty() ? "3" : s.detIntervalVal;
        int detIndex = -1;
        for (int i = 1; i <= 6; i++) {
            if (String.valueOf(i).equals(want)) {
                detIndex = i - 1;
            }
        }
        detControl.setSelectedIndex(detIndex);
        if ("1".equals(want)) {
            detDesc.setText(getString(R.string.det_desc_1));
        } else if ("2".equals(want)) {
            detDesc.setText(getString(R.string.det_desc_2));
        } else if ("3".equals(want)) {
            detDesc.setText(getString(R.string.det_desc_3));
        } else if (detIndex >= 0) {
            detDesc.setText(getString(R.string.det_desc_n, want));
        } else {
            detDesc.setText(getString(R.string.det_desc_custom, s.detIntervalVal));
        }
        String propTag = getString(R.string.det_meta_cfg,
                s.detIntervalVal.isEmpty() ? getString(R.string.det_meta_default) : s.detIntervalVal);
        boolean detPending = fresh && !s.rtDetInterval.isEmpty() && !want.equals(s.rtDetInterval);
        if (fresh && !s.rtDetInterval.isEmpty()) {
            propTag += getString(R.string.det_meta_rt, s.rtDetInterval)
                    + (detPending ? getString(R.string.det_meta_pending) : "");
        }
        if (fresh && "1".equals(s.controllerMode)) {
            propTag += getString(R.string.det_meta_ctrl_cap);
        }
        detMeta.setText(propTag);
        detMeta.setTextColor(detPending ? Ui.AMBER : Ui.TEXT_3);

        // System menu gesture
        String mgNorm = normalizeMenuGesture(s.menuGestureVal);
        int mgIndex = "pico".equals(mgNorm) ? 0 : "quest".equals(mgNorm) ? 1 : "off".equals(mgNorm) ? 2 : -1;
        menuGestureControl.setSelectedIndex(mgIndex);
        String domNorm = normalizeDominantHand(s.dominantHandVal);
        String domHandName = "left".equals(domNorm)
                ? getString(R.string.hand_ext_dom_left)
                : getString(R.string.hand_ext_dom_right);
        if (mgIndex == 0) {
            menuGestureDesc.setText(getString(R.string.menu_gesture_desc_pico));
        } else if (mgIndex == 1) {
            menuGestureDesc.setText(getString(R.string.menu_gesture_desc_quest, domHandName));
        } else if (mgIndex == 2) {
            menuGestureDesc.setText(getString(R.string.menu_gesture_desc_off));
        } else {
            menuGestureDesc.setText(getString(R.string.menu_gesture_desc_custom, s.menuGestureVal));
        }
        String mgCfgText = s.menuGestureVal.isEmpty()
                ? getString(R.string.menu_gesture_meta_default)
                : menuGestureLabel(mgNorm);
        String mgMetaText = getString(R.string.det_meta_cfg, mgCfgText);
        String rtMgNorm = s.rtMenuGesture.isEmpty() ? "" : normalizeMenuGesture(s.rtMenuGesture);
        boolean mgPending = fresh && !rtMgNorm.isEmpty() && !mgNorm.equals(rtMgNorm);
        if (fresh && !rtMgNorm.isEmpty()) {
            mgMetaText += getString(R.string.det_meta_rt, menuGestureLabel(rtMgNorm))
                    + (mgPending ? getString(R.string.det_meta_pending) : "");
        }
        menuGestureMeta.setText(mgMetaText);
        menuGestureMeta.setTextColor(mgPending ? Ui.AMBER : Ui.TEXT_3);

        if (lastLogRefreshClock.isEmpty()) {
            setLogState(getString(R.string.log_state_synced), Ui.SAGE, false);
        } else {
            setLogState(getString(R.string.log_state_clock, lastLogRefreshClock), Ui.SAGE, false);
        }
    }

    private void renderMultimodal(StatusSnapshot s) {
        if (!s.daemonReachable) {
            mmBadge.set(getString(s.connecting ? R.string.mm_badge_reading : R.string.mm_badge_unknown),
                    Ui.NEUTRAL, false);
            mmMeta.setText(getString(s.connecting ? R.string.mm_meta_reading : R.string.mm_meta_disconnected));
            mmEnableRow.setChecked(false, false);
            mmSuppressRow.setChecked(false, false);
            mmCmControl.setSelectedIndex(-1);
            mmCmMeta.setText("");
            renderHandExt(s);
            return;
        }
        if (s.mmLayerInstalled) {
            mmBadge.set(getString(R.string.mm_badge_ready), Ui.SAGE, false);
        } else {
            mmBadge.set(getString(R.string.mm_badge_unmounted), Ui.AMBER, false);
        }
        boolean mmOn = !"0".equals(s.mmEnableVal);
        boolean suppressOn = !"0".equals(s.mmSuppressVal);
        String cm = s.mmSuppressCmVal.isEmpty() ? "13" : s.mmSuppressCmVal;
        mmEnableRow.setChecked(mmOn, true);
        mmSuppressRow.setChecked(suppressOn, true);
        int cmIndex = -1;
        for (int i = 0; i < CM_VALUES.length; i++) {
            if (CM_VALUES[i].equals(cm)) {
                cmIndex = i;
            }
        }
        mmCmControl.setSelectedIndex(cmIndex);
        mmCmMeta.setText(cmIndex >= 0 ? "" : getString(R.string.mm_cm_custom, cm));
        mmMeta.setText(getString(R.string.mm_meta_summary,
                getString(mmOn ? R.string.state_on : R.string.state_off),
                getString(suppressOn ? R.string.state_on : R.string.state_off),
                cm));
        renderHandExt(s);
    }

    private void renderHandExt(StatusSnapshot s) {
        if (!s.daemonReachable) {
            handExtBadge.set(getString(s.connecting ? R.string.mm_badge_reading : R.string.mm_badge_unknown),
                    Ui.NEUTRAL, false);
            handExtMeta.setText(getString(s.connecting ? R.string.mm_meta_reading : R.string.mm_meta_disconnected));
            handExtEnableRow.setChecked(false, false);
            dominantHandControl.setSelectedIndex(-1);
            return;
        }
        if (s.mmLayerInstalled) {
            handExtBadge.set(getString(R.string.mm_badge_ready), Ui.SAGE, false);
        } else {
            handExtBadge.set(getString(R.string.mm_badge_unmounted), Ui.AMBER, false);
        }
        boolean extOn = !"0".equals(s.handExtEnableVal);
        handExtEnableRow.setChecked(extOn, true);
        String domNorm = normalizeDominantHand(s.dominantHandVal);
        int domIdx = "right".equals(domNorm) ? 1 : "left".equals(domNorm) ? 2 : 0;
        dominantHandControl.setSelectedIndex(domIdx);
        String domLabel = domIdx == 1 ? getString(R.string.hand_ext_dom_right)
                : domIdx == 2 ? getString(R.string.hand_ext_dom_left)
                : getString(R.string.hand_ext_dom_auto);
        handExtMeta.setText(getString(R.string.hand_ext_meta_summary,
                getString(extOn ? R.string.state_on : R.string.state_off),
                domLabel));
    }

    private void updatePills(StatusSnapshot s) {
        if (!s.daemonReachable) {
            chipPid.set(getString(R.string.pill_pid_none), Ui.NEUTRAL, false);
            chipRuntime.set(getString(s.connecting ? R.string.pill_daemon_connecting : R.string.pill_daemon_disconnected),
                    s.connecting ? Ui.ACCENT : Ui.AMBER, s.connecting);
            chipInput.set(getString(R.string.pill_input_unknown), Ui.NEUTRAL, false);
            chipCtrl.setVisibility(View.GONE);
            chipLib.set(getString(R.string.pill_lib_unknown), Ui.NEUTRAL, false);
            optQuest.setReadiness(getString(R.string.ready_unknown), Ui.NEUTRAL, false);
            optStock.setReadiness(getString(R.string.ready_unknown), Ui.NEUTRAL, false);
            return;
        }

        boolean fresh = s.serviceAlive && s.runtimeFresh;
        String shownPid = s.serviceAlive ? (!s.servicePid.isEmpty() ? s.servicePid : s.pid) : "—";
        if (shownPid.isEmpty()) shownPid = "—";
        chipPid.set(getString(R.string.pill_pid_gen, shownPid,
                        (fresh && s.switchGen >= 0) ? String.valueOf(s.switchGen) : "—"),
                s.serviceAlive ? Ui.SAGE : Ui.NEUTRAL, false);

        if (!s.serviceAlive) {
            chipRuntime.set(getString(R.string.pill_rt_offline), Ui.NEUTRAL, false);
        } else if (!s.runtimeFresh) {
            chipRuntime.set(getString(R.string.pill_rt_pending), Ui.AMBER, true);
        } else if ("STOPPED".equals(s.runtimeState)) {
            chipRuntime.set(getString(R.string.pill_rt_stopped), Ui.NEUTRAL, false);
        } else if ("RUNNING".equals(s.runtimeState)) {
            chipRuntime.set(getString(R.string.pill_rt_running), Ui.SAGE, false);
        } else if (s.runtimeState.isEmpty()) {
            chipRuntime.set(getString(R.string.pill_rt_synced), Ui.SAGE, false);
        } else {
            chipRuntime.set(getString(R.string.pill_rt_state, s.runtimeState), Ui.SAGE, false);
        }

        if ("0".equals(s.activeInputDevice)) {
            chipInput.set(getString(R.string.pill_input_ctrl), Ui.SAGE, false);
        } else if ("1".equals(s.activeInputDevice)) {
            chipInput.set(getString(R.string.pill_input_hand), Ui.ACCENT, false);
        } else {
            chipInput.set(getString(R.string.pill_input_unreported), Ui.NEUTRAL, false);
        }

        if (fresh && "1".equals(s.controllerMode)) {
            chipCtrl.setVisibility(View.VISIBLE);
            chipCtrl.set(getString(R.string.pill_ctrl_mode), Ui.AMBER, false);
        } else {
            chipCtrl.setVisibility(View.GONE);
        }

        if (s.origLibExists) {
            chipLib.set(getString(R.string.pill_lib_ok), Ui.SAGE, false);
        } else {
            chipLib.set(getString(R.string.pill_lib_missing), Ui.AMBER, false);
        }

        if (!s.serviceAlive) {
            optQuest.setReadiness(getString(R.string.ready_offline), Ui.NEUTRAL, false);
            optStock.setReadiness(getString(R.string.ready_offline), Ui.NEUTRAL, false);
            return;
        }
        if (!fresh) {
            optQuest.setReadiness(getString(R.string.ready_pending), Ui.NEUTRAL, false);
            optStock.setReadiness(getString(R.string.ready_pending), Ui.NEUTRAL, false);
            return;
        }
        if ("1".equals(s.questDegraded)) {
            optQuest.setReadiness(getString(R.string.card_degraded), Ui.AMBER, false);
        } else if ("1".equals(s.questReady)) {
            optQuest.setReadiness(getString(R.string.ready_ok), Ui.SAGE, false);
        } else if (s.questReady.isEmpty()) {
            optQuest.setReadiness(getString(R.string.status_unreported), Ui.NEUTRAL, false);
        } else {
            optQuest.setReadiness(getString(R.string.ready_not_ready), Ui.NEUTRAL, false);
        }

        if ("1".equals(s.stockInitializing)) {
            optStock.setReadiness(getString(R.string.card_cold_loading), Ui.AMBER, true);
        } else if ("1".equals(s.stockFailed)) {
            optStock.setReadiness(getString(R.string.card_load_failed), Ui.DANGER, false);
        } else if ("1".equals(s.stockReady)) {
            optStock.setReadiness(getString(R.string.ready_ok), Ui.SAGE, false);
        } else if (s.stockReady.isEmpty()) {
            optStock.setReadiness(getString(R.string.status_unreported), Ui.NEUTRAL, false);
        } else {
            optStock.setReadiness(getString(R.string.ready_unloaded), Ui.NEUTRAL, false);
        }
    }

    private void showBanner(int glyph, int tone, String text) {
        engineBanner.setVisibility(View.VISIBLE);
        engineBanner.setBackground(Ui.rounded(Ui.alpha(tone, 0x12), Ui.alpha(tone, 0x38), dpf(14), Math.max(1, dp(1))));
        ImageView iv = (ImageView) engineBanner.getChildAt(0);
        iv.setImageDrawable(new Glyph(glyph, dp(20), Ui.soft(tone, 0.15f)));
        engineBannerText.setText(text);
        engineBannerText.setTextColor(Ui.soft(tone, 0.65f));
    }

    private void renderLogs(StatusSnapshot s) {
        logList.removeAllViews();
        if (!s.daemonReachable) {
            addLogRow("", 'W', s.message);
            return;
        }
        if (s.logLines.isEmpty()) {
            TextView empty = Ui.text(this, getString(R.string.log_empty), 14, Ui.TEXT_3, Ui.MONO);
            empty.setGravity(Gravity.CENTER);
            logList.addView(empty, new LinearLayout.LayoutParams(-1, dp(108)));
            return;
        }
        for (String raw : s.logLines) {
            LogEntry e = LogEntry.parse(raw);
            addLogRow(e.time, e.level, e.styledMessage());
        }
    }

    private void addLogRow(String time, char level, CharSequence message) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(7), 0, dp(7));

        TextView tvTime = Ui.text(this, time.length() > 8 ? time.substring(0, 8) : time,
                13, Ui.TEXT_3, Ui.MONO);
        tvTime.setMinWidth(dp(76));
        row.addView(tvTime);

        int lc = LogEntry.levelColor(level);
        TextView tvLevel = Ui.text(this, String.valueOf(level), 11.5f, Ui.soft(lc, 0.2f), Ui.MONO);
        tvLevel.setGravity(Gravity.CENTER);
        tvLevel.setBackground(Ui.rounded(Ui.alpha(lc, 0x1C), Ui.alpha(lc, 0x48), dpf(5), Math.max(1, dp(1))));
        LinearLayout.LayoutParams llp = new LinearLayout.LayoutParams(dp(22), dp(20));
        llp.topMargin = dp(1);
        llp.rightMargin = dp(12);
        row.addView(tvLevel, llp);

        TextView tvMsg = Ui.text(this, message, 13.5f, Ui.LOG_TEXT, Ui.MONO);
        tvMsg.setLineSpacing(dpf(3), 1f);
        tvMsg.setTextIsSelectable(false);
        row.addView(tvMsg, new LinearLayout.LayoutParams(0, -2, 1f));

        if (logList.getChildCount() > 0) {
            logList.addView(Ui.divider(this), new LinearLayout.LayoutParams(-1, 1));
        }
        logList.addView(row, matchWrap(0));
    }

    private void setLogState(String text, int color, boolean pulsing) {
        logState.setText(text);
        logState.setTextColor(color == Ui.SAGE ? Ui.TEXT_3 : Ui.soft(color, 0.2f));
        logDot.setState(color, pulsing, true);
    }

    private void setControlsEnabled(boolean enabled) {
        setControlsEnabled(enabled, false);
    }

    private void setControlsEnabled(boolean enabled, boolean keepEnginesInteractive) {
        busy = !enabled;
        boolean enginesEnabled = enabled || keepEnginesInteractive;
        optQuest.setEnabled(enginesEnabled);
        optStock.setEnabled(enginesEnabled);
        detControl.setEnabled(enabled);
        menuGestureControl.setEnabled(enabled);
        mmEnableRow.setEnabled(enabled);
        mmSuppressRow.setEnabled(enabled);
        mmCmControl.setEnabled(enabled);
        handExtEnableRow.setEnabled(enabled);
        dominantHandControl.setEnabled(enabled);
        btnVrTest.setEnabled(enabled);
        btnReset.setEnabled(enabled);
        btnRetry.setEnabled(enabled);
        btnRefresh.setEnabled(enabled);
        btnRestart.setEnabled(enabled);
        float a = enginesEnabled ? 1f : 0.85f;
        optQuest.setAlpha(a);
        optStock.setAlpha(a);
        if (busy) {
            setLogState(getString(R.string.log_state_busy), Ui.ACCENT, true);
        }
    }

    // ------------------------------------------------------------------ utils

    private void postUi(Runnable r) {
        if (!destroyed) {
            mainHandler.post(() -> {
                if (!destroyed && !isFinishing()) {
                    r.run();
                }
            });
        }
    }

    private void showToast(String msg) {
        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
    }

    private LinearLayout.LayoutParams matchWrap(int topMarginDp) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, -2);
        lp.topMargin = dp(topMarginDp);
        return lp;
    }

    private LinearLayout.LayoutParams hairline(int topMarginDp) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-1, Math.max(1, dp(1)));
        lp.topMargin = dp(topMarginDp);
        return lp;
    }

    /** Full-width row whose inner padding aligns its text with the card content edge. */
    private LinearLayout.LayoutParams bleed(int topMarginDp) {
        LinearLayout.LayoutParams lp = matchWrap(topMarginDp);
        lp.leftMargin = -dp(14);
        lp.rightMargin = -dp(14);
        return lp;
    }

    private int dp(float v) {
        return Ui.dp(this, v);
    }

    private float dpf(float v) {
        return Ui.dpf(this, v);
    }
}
