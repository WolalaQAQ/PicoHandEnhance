package com.pico.handenhance;

import android.app.Activity;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.media.AudioManager;
import android.media.ToneGenerator;
import android.os.Bundle;
import android.util.Log;
import android.view.KeyEvent;
import android.view.WindowManager;

import java.util.Locale;

/**
 * Immersive OpenXR VR Activity (dedicated :xrtest process) that consumes all 4 standard OpenXR
 * extensions live through libopenxr_forwardloader.so and renders a stereo Quad HUD in front of the user.
 */
public final class HandTestActivity extends Activity {

    private static final String TAG = "PHE_HandTest";
    private static final int HUD_W = 1080;
    private static final int HUD_H = 720;
    private static final float DESIGN_W = 1440f;
    private static final float DESIGN_H = 960f;

    // XR_FB_hand_tracking_aim status bits
    private static final int AIM_COMPUTED        = 0x0001;
    private static final int AIM_VALID           = 0x0002;
    private static final int AIM_INDEX_PINCHING  = 0x0004;
    private static final int AIM_MIDDLE_PINCHING = 0x0008;
    private static final int AIM_RING_PINCHING   = 0x0010;
    private static final int AIM_LITTLE_PINCHING = 0x0020;
    private static final int AIM_SYSTEM_GESTURE  = 0x0040;
    private static final int AIM_DOMINANT_HAND   = 0x0080;
    private static final int AIM_MENU_PRESSED    = 0x0100;

    private static volatile boolean nativeLoaded = false;

    static {
        try {
            System.loadLibrary("phe_handtest");
            nativeLoaded = true;
        } catch (Throwable t) {
            Log.e(TAG, "Failed to load libphe_handtest.so", t);
        }
    }

    private static native int nativeRunSession(
            android.content.Context appCtx,
            HandTestActivity callback,
            Bitmap hudBitmap,
            int hudW,
            int hudH);

    private static native void nativeRequestStop();

    private static native void nativeRequestRecenter();

    private Thread xrThread;
    private Bitmap hudBitmap;
    private Canvas hudCanvas;
    private ToneGenerator toneGen;
    private boolean zhLocale;

    // Pre-allocated paints for zero-GC 30Hz Canvas rendering
    private final Paint pFill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint pStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint pText = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint pMono = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF rTmp = new RectF();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        zhLocale = Locale.getDefault().getLanguage().startsWith("zh");

        if (!nativeLoaded) {
            finish();
            return;
        }

        hudBitmap = Bitmap.createBitmap(HUD_W, HUD_H, Bitmap.Config.ARGB_8888);
        hudCanvas = new Canvas(hudBitmap);

        pStroke.setStyle(Paint.Style.STROKE);
        pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
        pMono.setTypeface(Typeface.MONOSPACE);

        try {
            toneGen = new ToneGenerator(AudioManager.STREAM_NOTIFICATION, 55);
        } catch (Throwable ignored) {
            toneGen = null;
        }

        xrThread = new Thread(() -> {
            int rc = -99;
            try {
                rc = nativeRunSession(HandTestActivity.this, HandTestActivity.this, hudBitmap, HUD_W, HUD_H);
            } catch (Throwable t) {
                Log.e(TAG, "nativeRunSession crashed", t);
            }
            Log.i(TAG, "VR tester thread exited rc=" + rc);
            runOnUiThread(() -> {
                if (!isFinishing()) {
                    finish();
                }
            });
        }, "PHE-XR-HandTest");
        xrThread.start();
    }

    @Override
    protected void onPause() {
        Log.i(TAG, "HandTestActivity onPause (keeping OpenXR session alive until STOPPING/EXITING or Back)");
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        nativeRequestStop();
        if (xrThread != null) {
            try {
                xrThread.join(1500);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            xrThread = null;
        }
        if (toneGen != null) {
            try {
                toneGen.release();
            } catch (Throwable ignored) {
            }
            toneGen = null;
        }
        if (hudBitmap != null) {
            hudBitmap.recycle();
            hudBitmap = null;
        }
        super.onDestroy();
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_BACK || keyCode == KeyEvent.KEYCODE_ESCAPE) {
            nativeRequestStop();
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    /** Called on the XR render thread by phe_handtest_jni.cpp before uploading the HUD texture. */
    @SuppressWarnings("unused")
    void onRenderHud(int[] ints, float[] floats, String[] strs, boolean newMgEvent) {
        if (newMgEvent && toneGen != null) {
            try {
                toneGen.startTone(ToneGenerator.TONE_PROP_BEEP, 45);
            } catch (Throwable ignored) {
            }
        }
        drawHud(hudCanvas, ints, floats, strs);
    }

    private void drawHud(Canvas c, int[] iv, float[] fv, String[] sv) {
        c.drawColor(Color.TRANSPARENT, android.graphics.PorterDuff.Mode.CLEAR);
        c.save();
        c.scale(HUD_W / DESIGN_W, HUD_H / DESIGN_H);
        drawHudDesign(c, iv, fv, sv);
        c.restore();
    }

    private void drawHudDesign(Canvas c, int[] iv, float[] fv, String[] sv) {
        final float W = DESIGN_W;
        final float H = DESIGN_H;

        // Outer translucent panel (slightly lighter alpha so 3D skinned hands stay comfortable below/around HUD)
        drawCard(c, 8, 8, W - 8, H - 8, 28, 0xCC12161F, 0x44FFFFFF, 2f);

        // Header bar
        int verAim = iv[0], verDs = iv[1], verMg = iv[2], verMm = iv[3];
        int mmResumed = iv[4], sessState = iv[5], fpsX10 = iv[6], syncRes = iv[7];
        int boundTap = iv[8], engActive = iv[9], hoveredBtn = iv[10], verMesh = iv[11];

        pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        pText.setTextSize(30f);
        pText.setColor(0xFFF3F6FC);
        c.drawText(zhLocale ? "PicoHandEnhance · OpenXR 标准扩展实测 HUD" : "PicoHandEnhance · OpenXR Live Tester HUD",
                36f, 56f, pText);

        pMono.setTextSize(18f);
        pMono.setColor(0xFF9AA5B8);
        String stateName = sessionStateName(sessState);
        String engLabel = engActive == 1 ? "QUEST" : "STOCK/OFF";
        String sub = String.format(Locale.US, "Engine: %s  |  State: %s  |  Sync: %d  |  %.1f FPS",
                engLabel, stateName, syncRes, fpsX10 / 10.0f);
        c.drawText(sub, 36f, 88f, pMono);

        // Extension version badges (top right)
        float bx = W - 36f;
        bx = drawBadgeRight(c, bx, 32f, verMm > 0 ? ("MM v" + verMm + (mmResumed == 1 ? " ON" : "")) : "MM OFF",
                verMm > 0 && mmResumed == 1 ? 0xFF2EA043 : 0xFF6E7681);
        bx = drawBadgeRight(c, bx - 8f, 32f, verMg > 0 ? "MG v" + verMg : "MG OFF",
                verMg > 0 ? 0xFF2EA043 : 0xFF6E7681);
        bx = drawBadgeRight(c, bx - 8f, 32f, verDs > 0 ? "DS v" + verDs : "DS OFF",
                verDs > 0 ? 0xFF2EA043 : 0xFF6E7681);
        bx = drawBadgeRight(c, bx - 8f, 32f, verMesh > 0 ? "MESH v" + verMesh : "MESH OFF",
                verMesh > 0 ? 0xFF2EA043 : 0xFF6E7681);
        drawBadgeRight(c, bx - 8f, 32f, verAim > 0 ? "AIM v" + verAim : "AIM OFF",
                verAim > 0 ? 0xFF2EA043 : 0xFF6E7681);

        // Divider under header
        pFill.setColor(0x28FFFFFF);
        c.drawRect(32f, 104f, W - 32f, 106f, pFill);

        // Two hand cards side by side
        drawHandCard(c, 0, 32f, 120f, 706f, 678f, iv, fv, sv);
        drawHandCard(c, 1, 734f, 120f, W - 32f, 678f, iv, fv, sv);

        // Bottom telemetry + event log (left)
        drawCard(c, 32f, 694f, 816f, H - 28f, 18, 0xCC191F2C, 0x26FFFFFF, 1.5f);
        pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        pText.setTextSize(20f);
        pText.setColor(0xFFE6EDF3);
        c.drawText(zhLocale ? "微手势实时事件流水" : "Recent Microgesture Events", 52f, 728f, pText);

        pMono.setTextSize(15.5f);
        pMono.setColor(0xFF8B949E);
        String metaLine = String.format(Locale.US, "pxr.quest_hand.mg=%s   bound(tap)=%d   loc='%s'",
                safeStr(sv, 2), boundTap, safeStr(sv, 3));
        c.drawText(metaLine, 52f, 756f, pMono);

        boolean anyEv = false;
        for (int i = 0; i < 5; i++) {
            String ev = safeStr(sv, 4 + i);
            if (!ev.isEmpty()) {
                anyEv = true;
                pMono.setTextSize(18f);
                pMono.setColor(i == 0 ? 0xFF56D364 : (i == 1 ? 0xFFC9D1D9 : 0xFF8B949E));
                c.drawText((i == 0 ? "▶ " : "  ") + ev, 52f, 790f + i * 27f, pMono);
            }
        }
        if (!anyEv) {
            pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            pText.setTextSize(18f);
            pText.setColor(0xFF6E7681);
            c.drawText(zhLocale ? "暂无触发——请尝试拇指在食指侧面左右/前后轻滑或拇指轻点"
                    : "No events yet — try thumb swipes or thumb tap on index side",
                    52f, 812f, pText);
        }

        // Bottom right: controls & ray-clickable buttons
        drawCard(c, 832f, 694f, W - 32f, H - 28f, 18, 0xCC191F2C, 0x26FFFFFF, 1.5f);
        pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        pText.setTextSize(20f);
        pText.setColor(0xFFE6EDF3);
        c.drawText(zhLocale ? "操作与测试提示" : "Controls & Tips", 854f, 728f, pText);

        pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
        pText.setTextSize(17.5f);
        pText.setColor(0xFFA8B3C5);
        c.drawText(zhLocale ? "• 食指/中指/无名指/小指依次捏合，核对进度条与 3D 指尖发光"
                : "• Pinch index/middle/ring/little to verify bars & 3D tips", 854f, 762f, pText);
        c.drawText(zhLocale ? "• 微手势：半握拳拇指贴食指侧面 → 轻敲 / 前后滑 / 左右拨"
                : "• Microgestures: relaxed fist, thumb taps/swipes index side", 854f, 790f, pText);
        c.drawText(zhLocale ? "• 多模态：拿起一只手柄放开另一只，同时可见 3D 手柄与裸手"
                : "• Multimodal: hold 1 controller + 1 bare hand in 3D view", 854f, 818f, pText);
        c.drawText(zhLocale ? "• Aim 准星 + 食指捏合点击下方按钮，或按手柄 B/Y / 返回键退出"
                : "• Point Aim cursor + pinch buttons, or press B/Y to exit", 854f, 846f, pText);

        // Ray-clickable buttons (UV aligned with hit_test_button in phe_handtest_jni.cpp)
        drawRayButton(c, W * 0.58f, H * 0.895f, W * 0.77f, H * 0.965f,
                zhLocale ? "重置面板位置" : "Recenter HUD",
                hoveredBtn == 1, 0xFF2D3A4F, 0xFF3F5980);
        drawRayButton(c, W * 0.79f, H * 0.895f, W * 0.97f, H * 0.965f,
                zhLocale ? "退出测试" : "Exit Tester",
                hoveredBtn == 2, 0xFF7D2E2E, 0xFFB83B3B);

        // Aim ray cursors on top of everything
        for (int h = 0; h < 2; h++) {
            int b = 12 + h * 26;
            int fb = h * 10;
            if (iv[b + 4] == 1) {
                float cx = fv[fb + 4] * W;
                float cy = fv[fb + 5] * H;
                boolean idxPinch = (iv[b + 3] & AIM_INDEX_PINCHING) != 0;
                int col = (h == 0) ? 0xFF39C5CF : 0xFFFF9B54;
                float rad = idxPinch ? 12f : 18f;
                pFill.setColor(idxPinch ? col : (col & 0x00FFFFFF) | 0x44000000);
                c.drawCircle(cx, cy, rad, pFill);
                pStroke.setColor(col);
                pStroke.setStrokeWidth(3.5f);
                c.drawCircle(cx, cy, rad, pStroke);
                pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
                pText.setTextSize(15f);
                pText.setColor(0xFFFFFFFF);
                c.drawText(h == 0 ? "L" : "R", cx - 5f, cy + 5f, pText);
            }
        }
    }

    private void drawHandCard(Canvas c, int h, float l, float t, float r, float bt,
                              int[] iv, float[] fv, String[] sv) {
        int b = 12 + h * 26;
        int fb = h * 10;
        boolean jointsOn = iv[b + 0] == 1;
        boolean dsOn = iv[b + 1] == 1;
        int dsSrc = iv[b + 2];
        int aimStatus = iv[b + 3];
        boolean ctrlOn = iv[b + 5] == 1;
        int mgActMask = iv[b + 6];
        int mgFloatAct = iv[b + 18];
        int mgFloatCnt = iv[b + 19];
        float ctrlDistCm = fv[fb + 6];
        float mgFloatVal = fv[fb + 7];
        String prof = safeStr(sv, h);

        int accent = (h == 0) ? 0xFF39C5CF : 0xFFFF9B54;
        drawCard(c, l, t, r, bt, 20, 0xD8181E2B, jointsOn ? ((accent & 0x00FFFFFF) | 0x88000000) : 0x26FFFFFF, 2f);

        // Title + Joints / DataSource / Controller pills
        pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        pText.setTextSize(25f);
        pText.setColor(accent);
        String handTitle = (h == 0)
                ? (zhLocale ? "左手 · LEFT" : "LEFT HAND")
                : (zhLocale ? "右手 · RIGHT" : "RIGHT HAND");
        c.drawText(handTitle, l + 22f, t + 40f, pText);

        float px = r - 18f;
        String ctrlTxt = ctrlOn
                ? (ctrlDistCm >= 0f ? String.format(Locale.US, "CTRL %.0fcm", ctrlDistCm) : "CTRL ON")
                : "CTRL OFF";
        px = drawBadgeRight(c, px, t + 16f, ctrlTxt, ctrlOn ? 0xFFD29922 : 0xFF484F58);
        String dsTxt = (dsSrc == 1 ? "DS:UNOB" : dsSrc == 2 ? "DS:CTRL" : "DS:--") + (dsOn ? " ON" : " OFF");
        px = drawBadgeRight(c, px - 8f, t + 16f, dsTxt, dsOn ? 0xFF1F6FEB : 0xFF484F58);
        drawBadgeRight(c, px - 8f, t + 16f, jointsOn ? "JOINTS ON" : "JOINTS OFF",
                jointsOn ? 0xFF2EA043 : 0xFF484F58);

        // Current interaction profile line
        pMono.setTextSize(16.5f);
        boolean isHandProf = "hand_interaction_ext".equals(prof);
        pMono.setColor(isHandProf ? 0xFF56D364 : 0xFFE3B341);
        c.drawText("Profile: " + prof + "   AimFlags: 0x" + Integer.toHexString(aimStatus), l + 22f, t + 72f, pMono);

        // Aim Status Flag Chips (XR_FB_hand_tracking_aim)
        float cy = t + 86f;
        float cx = l + 22f;
        cx = drawStatusChip(c, cx, cy, "COMPUTED", (aimStatus & AIM_COMPUTED) != 0, 0xFF388BFD);
        cx = drawStatusChip(c, cx + 8f, cy, "VALID", (aimStatus & AIM_VALID) != 0, 0xFF2EA043);
        cx = drawStatusChip(c, cx + 8f, cy, "DOMINANT", (aimStatus & AIM_DOMINANT_HAND) != 0, 0xFF8957E5);
        cx = drawStatusChip(c, cx + 8f, cy, "SYS_GEST", (aimStatus & AIM_SYSTEM_GESTURE) != 0, 0xFFD29922);
        drawStatusChip(c, cx + 8f, cy, "MENU", (aimStatus & AIM_MENU_PRESSED) != 0, 0xFFF85149);

        // 4-Finger Pinch Bars
        String[] fNames = zhLocale
                ? new String[]{"食指 Index", "中指 Middle", "无名指 Ring", "小指 Little"}
                : new String[]{"Index", "Middle", "Ring", "Little"};
        int[] fBits = {AIM_INDEX_PINCHING, AIM_MIDDLE_PINCHING, AIM_RING_PINCHING, AIM_LITTLE_PINCHING};

        float barTop = t + 136f;
        for (int f = 0; f < 4; f++) {
            float y = barTop + f * 48f;
            float val = Math.max(0f, Math.min(1f, fv[fb + f]));
            boolean pinching = (aimStatus & fBits[f]) != 0;

            pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, pinching ? Typeface.BOLD : Typeface.NORMAL));
            pText.setTextSize(19f);
            pText.setColor(pinching ? 0xFFFFD33D : 0xFFC9D1D9);
            c.drawText(fNames[f], l + 22f, y + 24f, pText);

            float bl = l + 158f;
            float br = r - 150f;
            drawCard(c, bl, y + 6f, br, y + 30f, 10, 0xFF0E131C, 0x33FFFFFF, 1f);
            float fillW = (br - bl) * val;
            if (fillW > 2f) {
                pFill.setColor(pinching ? 0xFFFF9B54 : accent);
                rTmp.set(bl, y + 6f, bl + fillW, y + 30f);
                c.drawRoundRect(rTmp, 10f, 10f, pFill);
            }

            pMono.setTextSize(18f);
            pMono.setColor(pinching ? 0xFFFFD33D : 0xFF8B949E);
            c.drawText(String.format(Locale.US, "%.2f %s", val, pinching ? "PINCH" : ""), br + 12f, y + 24f, pMono);
        }

        // Divider before Microgestures
        pFill.setColor(0x22FFFFFF);
        c.drawRect(l + 20f, t + 336f, r - 20f, t + 338f, pFill);

        // 5 Microgesture Tiles (XR_META_hand_tracking_microgestures)
        pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        pText.setTextSize(19f);
        pText.setColor(0xFFE6EDF3);
        c.drawText(zhLocale ? "微手势 (XR_META_hand_tracking_microgestures)" : "Microgestures (META)",
                l + 22f, t + 368f, pText);

        String[] mgSym = {"←", "→", "↑", "↓", "●"};
        String[] mgLbl = zhLocale
                ? new String[]{"左滑", "右滑", "前滑", "后滑", "拇指点"}
                : new String[]{"Left", "Right", "Fwd", "Back", "Tap"};

        float tileAreaL = l + 20f;
        float tileW = ((r - 20f) - tileAreaL - 4f * 10f) / 5f;
        float tileT = t + 382f;
        float tileB = t + 506f;

        for (int s = 0; s < 5; s++) {
            float tl = tileAreaL + s * (tileW + 10f);
            float tr = tl + tileW;
            boolean active = (mgActMask & (1 << s)) != 0;
            int count = iv[b + 8 + s];
            int flashMs = iv[b + 13 + s];
            float flash = Math.max(0f, Math.min(1f, flashMs / 900.0f));

            int bg = flash > 0.01f
                    ? blendColor(0xFF1F2736, 0xFF2EA043, 0.25f + 0.75f * flash)
                    : (active ? 0xFF1E2635 : 0xFF131822);
            int bd = flash > 0.01f ? 0xFF56D364 : (active ? 0x5539C5CF : 0x22FFFFFF);
            drawCard(c, tl, tileT, tr, tileB, 14, bg, bd, flash > 0.01f ? 3f : 1.5f);

            // Active status dot
            pFill.setColor(flash > 0.01f ? 0xFFFFFFFF : (active ? 0xFF3FB950 : 0xFF484F58));
            c.drawCircle(tr - 14f, tileT + 14f, 5f, pFill);

            pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
            pText.setTextSize(34f);
            pText.setColor(flash > 0.01f ? 0xFFFFFFFF : (active ? 0xFFE6EDF3 : 0xFF6E7681));
            float symW = pText.measureText(mgSym[s]);
            c.drawText(mgSym[s], (tl + tr - symW) * 0.5f, tileT + 54f, pText);

            pText.setTextSize(17.5f);
            float lblW = pText.measureText(mgLbl[s]);
            c.drawText(mgLbl[s], (tl + tr - lblW) * 0.5f, tileT + 84f, pText);

            pMono.setTextSize(16f);
            pMono.setColor(count > 0 ? 0xFFFFD33D : 0xFF6E7681);
            String cntTxt = "x" + count;
            float cw = pMono.measureText(cntTxt);
            c.drawText(cntTxt, (tl + tr - cw) * 0.5f, tileT + 110f, pMono);
        }

        // Float-on-click live readout
        pMono.setTextSize(16.5f);
        pMono.setColor(mgFloatAct == 1 ? 0xFF9ECBFF : 0xFF6E7681);
        c.drawText(String.format(Locale.US, "FloatAction(tap_thumb): active=%d  val=%.1f  hits=%d",
                mgFloatAct, mgFloatVal, mgFloatCnt), l + 22f, t + 538f, pMono);
    }

    private void drawCard(Canvas c, float l, float t, float r, float b, float rad, int fill, int stroke, float sw) {
        rTmp.set(l, t, r, b);
        pFill.setColor(fill);
        c.drawRoundRect(rTmp, rad, rad, pFill);
        if (sw > 0f && (stroke >>> 24) > 0) {
            pStroke.setColor(stroke);
            pStroke.setStrokeWidth(sw);
            c.drawRoundRect(rTmp, rad, rad, pStroke);
        }
    }

    private float drawBadgeRight(Canvas c, float rightX, float topY, String text, int color) {
        pMono.setTextSize(15.5f);
        float tw = pMono.measureText(text);
        float w = tw + 20f;
        float h = 30f;
        float lx = rightX - w;
        drawCard(c, lx, topY, rightX, topY + h, 15f, (color & 0x00FFFFFF) | 0x33000000, color, 1.5f);
        pMono.setColor(0xFFF0F6FC);
        c.drawText(text, lx + 10f, topY + 21f, pMono);
        return lx;
    }

    private float drawStatusChip(Canvas c, float leftX, float topY, String text, boolean on, int onColor) {
        pMono.setTextSize(14.5f);
        float tw = pMono.measureText(text);
        float w = tw + 18f;
        float h = 28f;
        int fill = on ? ((onColor & 0x00FFFFFF) | 0x44000000) : 0xFF131720;
        int bd = on ? onColor : 0x336E7681;
        drawCard(c, leftX, topY, leftX + w, topY + h, 8f, fill, bd, 1.5f);
        pMono.setColor(on ? 0xFFFFFFFF : 0xFF6E7681);
        c.drawText(text, leftX + 9f, topY + 19.5f, pMono);
        return leftX + w;
    }

    private void drawRayButton(Canvas c, float l, float t, float r, float b, String text,
                               boolean hovered, int baseCol, int hoverCol) {
        drawCard(c, l, t, r, b, 16f, hovered ? hoverCol : baseCol,
                hovered ? 0xFFFFFFFF : 0x55FFFFFF, hovered ? 3f : 1.5f);
        pText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        pText.setTextSize(22f);
        pText.setColor(0xFFFFFFFF);
        float tw = pText.measureText(text);
        c.drawText(text, (l + r - tw) * 0.5f, (t + b) * 0.5f + 8f, pText);
    }

    private static int blendColor(int a, int b, float t) {
        int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
        int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
        int rr = Math.round(ar + (br - ar) * t);
        int rg = Math.round(ag + (bg - ag) * t);
        int rb = Math.round(ab + (bb - ab) * t);
        return 0xFF000000 | (rr << 16) | (rg << 8) | rb;
    }

    private static String safeStr(String[] arr, int i) {
        if (arr == null || i < 0 || i >= arr.length || arr[i] == null) return "";
        return arr[i];
    }

    private static String sessionStateName(int s) {
        switch (s) {
            case 1: return "IDLE";
            case 2: return "READY";
            case 3: return "SYNC";
            case 4: return "VISIBLE";
            case 5: return "FOCUSED";
            case 6: return "STOPPING";
            default: return "S" + s;
        }
    }
}
