package org.ioswine.surface;

import android.animation.ValueAnimator;
import android.app.Activity;
import android.app.Dialog;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.LinearGradient;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.animation.DecelerateInterpolator;
import android.widget.Checkable;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

/** iOS 18 look-alike building blocks: palette, type, inset-grouped cards, controls, glyphs. */
final class IosKit {
    static final int W_REGULAR = 400, W_MEDIUM = 500, W_SEMIBOLD = 600, W_BOLD = 700;
    static final int BTN_FILLED = 0, BTN_TINTED = 1, BTN_GRAY = 2, BTN_DESTRUCTIVE = 3, BTN_PLAIN = 4;

    /** System colors (UIColor semantic values, light and dark). */
    static final class Palette {
        final boolean dark;
        final int bg, card, pressed, label, secondary, tertiary, separator, fill, segment, segmentSelected,
                bar, switchOff, blue, green, orange, red, gray, indigo, teal;

        private Palette(boolean dark, boolean elevated) {
            this.dark = dark;
            bg = dark ? (elevated ? 0xFF1C1C1E : 0xFF000000) : 0xFFF2F2F7;
            card = dark ? (elevated ? 0xFF2C2C2E : 0xFF1C1C1E) : 0xFFFFFFFF;
            pressed = dark ? (elevated ? 0xFF3A3A3C : 0xFF2C2C2E) : 0xFFE5E5EA;
            label = dark ? 0xFFFFFFFF : 0xFF000000;
            secondary = dark ? 0x99EBEBF5 : 0x993C3C43;
            tertiary = dark ? 0x4DEBEBF5 : 0x4D3C3C43;
            separator = dark ? 0xFF38383A : 0xFFC6C6C8;
            fill = dark ? 0x3D767680 : 0x1F767680;
            segment = dark ? (elevated ? 0xFF3A3A3C : 0xFF2C2C2E) : 0xFFE3E3E8;
            segmentSelected = dark ? 0xFF636366 : 0xFFFFFFFF;
            bar = dark ? 0xF0161618 : 0xF0F9F9F9;
            switchOff = dark ? 0xFF39393D : 0xFFE9E9EB;
            blue = dark ? 0xFF0A84FF : 0xFF007AFF;
            green = dark ? 0xFF30D158 : 0xFF34C759;
            orange = dark ? 0xFFFF9F0A : 0xFFFF9500;
            red = dark ? 0xFFFF453A : 0xFFFF3B30;
            gray = 0xFF8E8E93;
            indigo = dark ? 0xFF5E5CE6 : 0xFF5856D6;
            teal = dark ? 0xFF40CBE0 : 0xFF30B0C7;
        }

        static Palette of(boolean dark) { return new Palette(dark, false); }
    }

    final Context ctx;
    final Palette p;
    private final float density;

    IosKit(Context ctx, boolean dark) { this(ctx, new Palette(dark, false)); }

    private IosKit(Context ctx, Palette palette) {
        this.ctx = ctx;
        this.p = palette;
        this.density = ctx.getResources().getDisplayMetrics().density;
    }

    /** Sheets and alerts sit one level up: lighter dark-mode surfaces. */
    IosKit elevated() { return new IosKit(ctx, new Palette(p.dark, true)); }

    int dp(float v) { return Math.round(v * density); }

    static int alpha(int color, int a) { return (color & 0x00FFFFFF) | (a << 24); }

    static Typeface face(int weight) { return Typeface.create(Typeface.DEFAULT, weight, false); }

    // ------------------------------------------------------------------
    // Type
    // ------------------------------------------------------------------

    TextView text(CharSequence s, float sp, int weight, int color) {
        TextView t = new TextView(ctx);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTypeface(face(weight));
        t.setTextColor(color);
        t.setIncludeFontPadding(false);
        return t;
    }

    /** Tabular figures, so live counters do not jitter. */
    TextView numbers(CharSequence s, float sp, int weight, int color) {
        TextView t = text(s, sp, weight, color);
        t.setFontFeatureSettings("tnum");
        return t;
    }

    TextView largeTitle(String s) {
        TextView t = text(s, 34, W_BOLD, p.label);
        t.setLetterSpacing(-0.01f);
        t.setPadding(dp(20), dp(8), dp(20), dp(6));
        t.setAccessibilityHeading(true);
        return t;
    }

    TextView sectionHeader(String s) {
        TextView t = text(s.toUpperCase(java.util.Locale.ROOT), 13, W_REGULAR, p.secondary);
        t.setPadding(dp(36), dp(22), dp(36), dp(7));
        t.setAccessibilityHeading(true);
        return t;
    }

    TextView footer(CharSequence s) {
        TextView t = text(s, 13, W_REGULAR, p.secondary);
        t.setPadding(dp(36), dp(7), dp(36), dp(2));
        t.setLineSpacing(dp(2), 1f);
        return t;
    }

    // ------------------------------------------------------------------
    // Containers
    // ------------------------------------------------------------------

    GradientDrawable rounded(int color, float radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(color);
        d.setCornerRadius(dp(radiusDp));
        return d;
    }

    /** One inset-grouped section card; children are clipped to its corners. */
    LinearLayout card() {
        LinearLayout c = new LinearLayout(ctx);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(rounded(p.card, 10));
        c.setClipToOutline(true);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(dp(16), 0, dp(16), 0);
        c.setLayoutParams(lp);
        return c;
    }

    /** iOS separators are one physical pixel, inset from the leading edge. */
    View hairline(int insetDp) {
        View v = new View(ctx);
        v.setBackgroundColor(p.separator);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 1);
        lp.setMarginStart(dp(insetDp));
        v.setLayoutParams(lp);
        v.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        return v;
    }

    /** Adds rows to a card with inset hairlines between them. */
    void addRows(LinearLayout card, int insetDp, View... rows) {
        for (int i = 0; i < rows.length; i++) {
            if (i > 0) card.addView(hairline(insetDp));
            card.addView(rows[i]);
        }
    }

    LinearLayout row() {
        LinearLayout r = new LinearLayout(ctx);
        r.setOrientation(LinearLayout.HORIZONTAL);
        r.setGravity(Gravity.CENTER_VERTICAL);
        r.setMinimumHeight(dp(44));
        r.setPadding(dp(16), dp(10), dp(16), dp(10));
        return r;
    }

    /** Pressed highlight for a tappable row (the card clips the corners). */
    void tappable(View v, View.OnClickListener click) {
        android.graphics.drawable.StateListDrawable bg = new android.graphics.drawable.StateListDrawable();
        bg.addState(new int[]{android.R.attr.state_pressed}, new ColorDrawable(p.pressed));
        bg.addState(new int[0], new ColorDrawable(Color.TRANSPARENT));
        v.setBackground(bg);
        v.setClickable(true);
        v.setFocusable(true);
        v.setOnClickListener(click);
    }

    static LinearLayout.LayoutParams weight(float w) {
        return new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, w);
    }

    // ------------------------------------------------------------------
    // Rows
    // ------------------------------------------------------------------

    /** Label on the left, live value (and optional state pill) on the right. */
    final class ValueRow {
        final LinearLayout view = row();
        final TextView label, value, pill;
        private final String name;

        ValueRow(String name) {
            this.name = name;
            label = text(name, 16, W_REGULAR, p.label);
            label.setMaxLines(1);
            view.addView(label, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT));
            value = numbers("—", 16, W_REGULAR, p.secondary);
            value.setGravity(Gravity.END);
            value.setMaxLines(2);
            value.setEllipsize(TextUtils.TruncateAt.END);
            LinearLayout.LayoutParams lp = weight(1);
            lp.setMarginStart(dp(12));
            view.addView(value, lp);
            pill = pill("", p.gray);
            pill.setVisibility(View.GONE);
            LinearLayout.LayoutParams pp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            pp.setMarginStart(dp(8));
            view.addView(pill, pp);
            view.setFocusable(true);
            view.setContentDescription(name);
        }

        /** Long values go under the label, full width. */
        ValueRow stacked() {
            view.setOrientation(LinearLayout.VERTICAL);
            view.setGravity(Gravity.NO_GRAVITY);
            view.removeAllViews();
            LinearLayout top = new LinearLayout(ctx);
            top.setGravity(Gravity.CENTER_VERTICAL);
            top.addView(label, weight(1));
            top.addView(pill, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT));
            view.addView(top);
            value.setGravity(Gravity.START);
            value.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
            value.setMaxLines(3);
            value.setPadding(0, dp(4), 0, 0);
            view.addView(value, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT));
            return this;
        }

        ValueRow set(String text) { return set(text, null, 0); }

        /** pillText null hides the pill. The row reads "Name: value, pill". */
        ValueRow set(String text, String pillText, int pillColor) {
            if (!text.contentEquals(value.getText())) value.setText(text);
            if (pillText == null) {
                pill.setVisibility(View.GONE);
            } else {
                setPill(pill, pillText, pillColor);
                pill.setVisibility(View.VISIBLE);
            }
            String desc = name + (text.isEmpty() ? "" : ": " + text) +
                    (pillText == null ? "" : (text.isEmpty() ? ": " : ", ") + pillText);
            if (!desc.contentEquals(view.getContentDescription())) view.setContentDescription(desc);
            return this;
        }
    }

    /** A Settings row with an iOS switch. */
    final class SwitchRow {
        final LinearLayout view = row();
        final IosSwitch toggle;
        final TextView label, detail;

        SwitchRow(String name, String badge, int badgeColor, String detailText, IosSwitch.Listener listener) {
            LinearLayout texts = new LinearLayout(ctx);
            texts.setOrientation(LinearLayout.VERTICAL);
            LinearLayout line = new LinearLayout(ctx);
            line.setGravity(Gravity.CENTER_VERTICAL);
            label = text(name, 16, W_REGULAR, p.label);
            line.addView(label);
            if (badge != null) {
                TextView b = badge(badge, badgeColor);
                LinearLayout.LayoutParams bp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT);
                bp.setMarginStart(dp(8));
                line.addView(b, bp);
            }
            texts.addView(line);
            detail = text(detailText == null ? "" : detailText, 12, W_REGULAR, p.secondary);
            detail.setPadding(0, dp(3), 0, 0);
            detail.setVisibility(detailText == null ? View.GONE : View.VISIBLE);
            texts.addView(detail);
            view.addView(texts, weight(1));
            toggle = new IosSwitch(ctx, IosKit.this);
            toggle.setContentDescription(name);
            toggle.setListener(listener);
            view.addView(toggle);
            view.setOnClickListener(v -> toggle.performClick());
            view.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        }

        void setEnabled(boolean enabled) {
            toggle.setEnabled(enabled);
            label.setAlpha(enabled ? 1f : 0.4f);
            view.setClickable(enabled);
        }
    }

    /** A tappable row with a trailing value and chevron. */
    LinearLayout linkRow(String name, String value, int color, View.OnClickListener click) {
        LinearLayout r = row();
        TextView l = text(name, 16, W_REGULAR, color);
        r.addView(l, weight(1));
        TextView v = numbers(value == null ? "" : value, 16, W_REGULAR, p.secondary);
        v.setTag("value");
        r.addView(v);
        View chevron = glyphView(Glyph.CHEVRON, p.tertiary, 14);
        LinearLayout.LayoutParams cp = new LinearLayout.LayoutParams(dp(14), dp(14));
        cp.setMarginStart(dp(6));
        r.addView(chevron, cp);
        tappable(r, click);
        r.setContentDescription(name + (value == null || value.isEmpty() ? "" : ": " + value));
        return r;
    }

    /** A button-like row (iOS action cell): colored label, no chevron. */
    LinearLayout actionRow(String name, int color, View.OnClickListener click) {
        LinearLayout r = row();
        r.addView(text(name, 16, W_REGULAR, color), weight(1));
        tappable(r, click);
        r.setContentDescription(name);
        return r;
    }

    // ------------------------------------------------------------------
    // Pills, badges, buttons
    // ------------------------------------------------------------------

    TextView pill(String s, int color) {
        TextView t = text(s, 12, W_SEMIBOLD, color);
        t.setPadding(dp(9), dp(3), dp(9), dp(3));
        t.setMaxLines(1);
        setPill(t, s, color);
        return t;
    }

    void setPill(TextView t, String s, int color) {
        if (!s.contentEquals(t.getText())) t.setText(s);
        Object old = t.getTag();
        if (!(old instanceof Integer) || (Integer) old != color) {
            t.setTag(color);
            t.setTextColor(color);
            t.setBackground(rounded(alpha(color, p.dark ? 0x40 : 0x26), 100));
        }
    }

    TextView badge(String s, int color) {
        TextView t = text(s, 10, W_BOLD, Color.WHITE);
        t.setLetterSpacing(0.04f);
        t.setPadding(dp(6), dp(2), dp(6), dp(2));
        t.setBackground(rounded(color, 4));
        return t;
    }

    TextView button(String s, int style, int glyph) {
        int fg, bg;
        switch (style) {
            case BTN_FILLED: fg = Color.WHITE; bg = p.blue; break;
            case BTN_DESTRUCTIVE: fg = p.red; bg = alpha(p.red, p.dark ? 0x33 : 0x1F); break;
            case BTN_GRAY: fg = p.label; bg = p.fill; break;
            case BTN_PLAIN: fg = p.blue; bg = Color.TRANSPARENT; break;
            default: fg = p.blue; bg = alpha(p.blue, p.dark ? 0x33 : 0x1F); break;
        }
        TextView b = text(s, 15, W_SEMIBOLD, fg);
        b.setGravity(Gravity.CENTER);
        b.setMinHeight(dp(34));
        b.setPadding(dp(14), dp(7), dp(14), dp(7));
        b.setMaxLines(1);
        b.setEllipsize(TextUtils.TruncateAt.END);
        b.setBackground(rounded(bg, 100));
        if (glyph != 0) {
            Glyph g = new Glyph(glyph, fg);
            g.setBounds(0, 0, dp(15), dp(15));
            b.setCompoundDrawablesRelative(g, null, null, null);
            b.setCompoundDrawablePadding(dp(5));
        }
        b.setClickable(true);
        b.setFocusable(true);
        b.setOnTouchListener(PRESS);
        b.setContentDescription(s);
        return b;
    }

    static void enable(View v, boolean enabled) {
        v.setEnabled(enabled);
        v.setAlpha(enabled ? 1f : 0.35f);
    }

    /** iOS controls dim while pressed instead of rippling. */
    static final View.OnTouchListener PRESS = (v, e) -> {
        if (!v.isEnabled()) return false;
        int a = e.getActionMasked();
        if (a == MotionEvent.ACTION_DOWN) v.animate().alpha(0.45f).setDuration(60).start();
        else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) v.animate().alpha(1f).setDuration(180).start();
        return false;
    };

    View glyphView(int kind, int color, float sizeDp) {
        View v = new View(ctx);
        v.setBackground(new Glyph(kind, color));
        v.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        v.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        return v;
    }

    /** Home-screen style monogram icon for an app. */
    View appIcon(String name, int top, int bottom, float sizeDp) {
        TextView t = text(name.isEmpty() ? "?" : name.substring(0, 1), sizeDp * 0.46f, W_SEMIBOLD, Color.WHITE);
        t.setGravity(Gravity.CENTER);
        GradientDrawable g = new GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, new int[]{top, bottom});
        g.setCornerRadius(dp(sizeDp * 0.225f));
        t.setBackground(g);
        t.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        t.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        return t;
    }

    // ------------------------------------------------------------------
    // Alert (iOS style), on top of an Activity
    // ------------------------------------------------------------------

    interface Choice { void chosen(int index); }

    /** Centered alert; destructive marks one button red; the last button is the bold default. */
    Dialog alert(Activity activity, String title, String message, String[] buttons, int destructive, Choice choice) {
        Dialog d = new Dialog(activity);
        d.requestWindowFeature(Window.FEATURE_NO_TITLE);
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setBackground(rounded(p.dark ? 0xF22C2C2E : 0xF2F9F9F9, 14));
        box.setClipToOutline(true);
        TextView t = text(title, 17, W_SEMIBOLD, p.label);
        t.setGravity(Gravity.CENTER);
        t.setPadding(dp(16), dp(19), dp(16), message == null ? dp(19) : dp(4));
        box.addView(t);
        if (message != null) {
            TextView m = text(message, 13, W_REGULAR, p.label);
            m.setGravity(Gravity.CENTER);
            m.setLineSpacing(dp(2), 1f);
            m.setPadding(dp(16), 0, dp(16), dp(19));
            box.addView(m);
        }
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(buttons.length == 2 ? LinearLayout.HORIZONTAL : LinearLayout.VERTICAL);
        for (int i = 0; i < buttons.length; i++) {
            final int index = i;
            if (buttons.length != 2 || i == 0) box.addView(hairlineFull());
            if (buttons.length == 2 && i == 1) {
                View v = new View(ctx);
                v.setBackgroundColor(p.separator);
                row.addView(v, new LinearLayout.LayoutParams(1, ViewGroup.LayoutParams.MATCH_PARENT));
            }
            boolean preferred = i == buttons.length - 1 && i != destructive;
            TextView b = text(buttons[i], 17, preferred ? W_SEMIBOLD : W_REGULAR, i == destructive ? p.red : p.blue);
            b.setGravity(Gravity.CENTER);
            b.setMinHeight(dp(44));
            tappable(b, v -> {
                d.dismiss();
                if (choice != null) choice.chosen(index);
            });
            b.setContentDescription(buttons[i]);
            if (buttons.length == 2) row.addView(b, weight(1));
            else box.addView(b, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(44)));
        }
        if (buttons.length == 2) box.addView(row);
        d.setContentView(box, new ViewGroup.LayoutParams(dp(270), ViewGroup.LayoutParams.WRAP_CONTENT));
        Window w = d.getWindow();
        if (w != null) w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        d.show();
        if (w != null) w.setLayout(dp(270), ViewGroup.LayoutParams.WRAP_CONTENT);
        return d;
    }

    private View hairlineFull() {
        View v = new View(ctx);
        v.setBackgroundColor(p.separator);
        v.setLayoutParams(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 1));
        return v;
    }

    // ------------------------------------------------------------------
    // Switch
    // ------------------------------------------------------------------

    static final class IosSwitch extends View implements Checkable {
        interface Listener { void changed(IosSwitch s, boolean checked); }

        private final IosKit kit;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private boolean checked;
        private float position;
        private ValueAnimator animator;
        private Listener listener;

        IosSwitch(Context c, IosKit kit) {
            super(c);
            this.kit = kit;
            setClickable(true);
            setFocusable(true);
            setLayerType(LAYER_TYPE_NONE, null);
        }

        void setListener(Listener l) { listener = l; }

        @Override protected void onMeasure(int w, int h) {
            setMeasuredDimension(kit.dp(51), kit.dp(31));
        }

        @Override public boolean isChecked() { return checked; }
        @Override public void toggle() { setChecked(!checked); }
        @Override public void setChecked(boolean on) { set(on, false); }

        void set(boolean on, boolean animate) {
            if (animator != null) animator.cancel();
            checked = on;
            float target = on ? 1f : 0f;
            if (animate && isAttachedToWindow()) {
                animator = ValueAnimator.ofFloat(position, target);
                animator.setDuration(220);
                animator.setInterpolator(new DecelerateInterpolator(1.6f));
                animator.addUpdateListener(a -> {
                    position = (float) a.getAnimatedValue();
                    invalidate();
                });
                animator.start();
            } else {
                position = target;
                invalidate();
            }
            refreshDrawableState();
        }

        @Override public boolean performClick() {
            if (!isEnabled()) return false;
            set(!checked, true);
            if (listener != null) listener.changed(this, checked);
            sendAccessibilityEvent(android.view.accessibility.AccessibilityEvent.TYPE_VIEW_CLICKED);
            super.performClick();
            return true;
        }

        @Override public boolean onTouchEvent(MotionEvent e) {
            if (!isEnabled()) return false;
            if (e.getActionMasked() == MotionEvent.ACTION_UP) {
                if (e.getX() >= -kit.dp(8) && e.getX() <= getWidth() + kit.dp(8)) performClick();
            }
            return true;
        }

        @Override public void setEnabled(boolean enabled) {
            super.setEnabled(enabled);
            setAlpha(enabled ? 1f : 0.4f);
        }

        @Override protected void onDraw(Canvas c) {
            float w = getWidth(), h = getHeight();
            paint.setShadowLayer(0, 0, 0, 0);
            paint.setColor(blend(kit.p.switchOff, kit.p.green, position));
            rect.set(0, 0, w, h);
            c.drawRoundRect(rect, h / 2, h / 2, paint);
            float r = h / 2 - kit.dp(2);
            float cx = h / 2 + position * (w - h);
            paint.setColor(Color.WHITE);
            paint.setShadowLayer(kit.dp(2), 0, kit.dp(1.5f), 0x30000000);
            c.drawCircle(cx, h / 2, r, paint);
        }

        @Override public void onInitializeAccessibilityNodeInfo(AccessibilityNodeInfo info) {
            super.onInitializeAccessibilityNodeInfo(info);
            info.setClassName(android.widget.Switch.class.getName());
            info.setCheckable(true);
            info.setChecked(checked);
            if (android.os.Build.VERSION.SDK_INT >= 30) info.setStateDescription(checked ? "On" : "Off");
        }

        private static int blend(int a, int b, float t) {
            int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255, aa = a >>> 24;
            int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255, ba = b >>> 24;
            return ((int) (aa + (ba - aa) * t) << 24) | ((int) (ar + (br - ar) * t) << 16) |
                    ((int) (ag + (bg - ag) * t) << 8) | (int) (ab + (bb - ab) * t);
        }
    }

    // ------------------------------------------------------------------
    // Segmented control
    // ------------------------------------------------------------------

    static final class Segmented extends LinearLayout {
        interface Listener { void selected(Segmented s, int index); }

        private final IosKit kit;
        private final TextView[] items;
        private final String description;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private float indicator;
        private int selected;
        private Listener listener;
        private ValueAnimator animator;

        Segmented(Context c, IosKit kit, String description, String[] labels, int selected, Listener l) {
            super(c);
            this.kit = kit;
            this.description = description;
            this.listener = l;
            setWillNotDraw(false);
            setPadding(kit.dp(2), kit.dp(2), kit.dp(2), kit.dp(2));
            items = new TextView[labels.length];
            for (int i = 0; i < labels.length; i++) {
                final int index = i;
                TextView t = kit.text(labels[i], 13, W_MEDIUM, kit.p.label);
                t.setGravity(Gravity.CENTER);
                t.setMaxLines(1);
                t.setEllipsize(TextUtils.TruncateAt.END);
                t.setMinHeight(kit.dp(28));
                t.setPadding(kit.dp(6), kit.dp(4), kit.dp(6), kit.dp(4));
                t.setClickable(true);
                t.setFocusable(true);
                t.setOnClickListener(v -> select(index, true));
                t.setAccessibilityDelegate(new AccessibilityDelegate() {
                    @Override public void onInitializeAccessibilityNodeInfo(View host, AccessibilityNodeInfo info) {
                        super.onInitializeAccessibilityNodeInfo(host, info);
                        info.setClassName(android.widget.RadioButton.class.getName());
                        info.setCheckable(true);
                        info.setChecked(index == Segmented.this.selected);
                    }
                });
                items[i] = t;
                addView(t, new LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            }
            this.selected = -1;
            select(selected, false);
        }

        int selected() { return selected; }

        void select(int index, boolean fromUser) {
            if (index < 0 || index >= items.length) return;
            boolean changed = index != selected;
            selected = index;
            for (int i = 0; i < items.length; i++) {
                items[i].setTypeface(face(i == index ? W_SEMIBOLD : W_MEDIUM));
                items[i].setSelected(i == index);
                items[i].setContentDescription(description + ": " + items[i].getText() + (i == index ? ", selected" : ""));
            }
            if (animator != null) animator.cancel();
            if (fromUser && isAttachedToWindow()) {
                animator = ValueAnimator.ofFloat(indicator, index);
                animator.setDuration(240);
                animator.setInterpolator(new DecelerateInterpolator(1.4f));
                animator.addUpdateListener(a -> {
                    indicator = (float) a.getAnimatedValue();
                    invalidate();
                });
                animator.start();
            } else {
                indicator = index;
                invalidate();
            }
            if (fromUser && changed && listener != null) listener.selected(this, index);
        }

        @Override public void setEnabled(boolean enabled) {
            super.setEnabled(enabled);
            for (TextView t : items) t.setEnabled(enabled);
            setAlpha(enabled ? 1f : 0.4f);
        }

        @Override protected void dispatchDraw(Canvas c) {
            float w = getWidth(), h = getHeight();
            int n = items.length;
            paint.setShadowLayer(0, 0, 0, 0);
            paint.setColor(kit.p.segment);
            rect.set(0, 0, w, h);
            c.drawRoundRect(rect, kit.dp(9), kit.dp(9), paint);
            float inner = w - getPaddingLeft() - getPaddingRight();
            float seg = inner / n;
            paint.setColor(kit.p.separator);
            for (int i = 1; i < n; i++) {
                if (Math.abs(i - indicator) < 1.01f || Math.abs(i - 1 - indicator) < 0.01f) continue;
                float x = getPaddingLeft() + seg * i;
                c.drawRect(x, h * 0.28f, x + 1, h * 0.72f, paint);
            }
            float left = getPaddingLeft() + seg * indicator;
            rect.set(left, getPaddingTop(), left + seg, h - getPaddingBottom());
            paint.setColor(kit.p.segmentSelected);
            paint.setShadowLayer(kit.dp(3), 0, kit.dp(1.5f), kit.p.dark ? 0x40000000 : 0x1F000000);
            c.drawRoundRect(rect, kit.dp(7), kit.dp(7), paint);
            paint.setShadowLayer(0, 0, 0, 0);
            super.dispatchDraw(c);
        }
    }

    // ------------------------------------------------------------------
    // Glyphs (SF Symbols look-alikes drawn in a 24-unit box)
    // ------------------------------------------------------------------

    static final class Glyph extends Drawable {
        static final int APPS = 1, STATUS = 2, SETTINGS = 3, IMPORT = 4, STOP = 5, PLAY = 6, LOGS = 7,
                REFRESH = 8, COPY = 9, CHEVRON = 10, STORAGE = 11, INFO = 12, CLOSE = 13, BOLT = 14, DOT = 15;

        private final int kind;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();
        private final Matrix matrix = new Matrix();
        private final Path scaled = new Path();
        private float scale = -1;
        private boolean stroke;

        Glyph(int kind, int color) {
            this.kind = kind;
            paint.setColor(color);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeJoin(Paint.Join.ROUND);
            build();
        }

        void setColor(int color) {
            paint.setColor(color);
            invalidateSelf();
        }

        private void build() {
            path.reset();
            switch (kind) {
                case APPS:
                    for (float y = 3; y < 20; y += 10.5f)
                        for (float x = 3; x < 20; x += 10.5f)
                            path.addRoundRect(new RectF(x, y, x + 7.5f, y + 7.5f), 2.2f, 2.2f, Path.Direction.CW);
                    break;
                case STATUS:
                    path.addRoundRect(new RectF(3.5f, 12.5f, 7.5f, 21), 1.8f, 1.8f, Path.Direction.CW);
                    path.addRoundRect(new RectF(10, 7.5f, 14, 21), 1.8f, 1.8f, Path.Direction.CW);
                    path.addRoundRect(new RectF(16.5f, 3, 20.5f, 21), 1.8f, 1.8f, Path.Direction.CW);
                    break;
                case SETTINGS: {
                    Path body = new Path();
                    body.addCircle(12, 12, 7.6f, Path.Direction.CW);
                    Matrix rot = new Matrix();
                    for (int i = 0; i < 8; i++) {
                        Path tooth = new Path();
                        tooth.addRoundRect(new RectF(10.2f, 1.6f, 13.8f, 7), 1, 1, Path.Direction.CW);
                        rot.setRotate(i * 45f, 12, 12);
                        tooth.transform(rot);
                        body.op(tooth, Path.Op.UNION);
                    }
                    Path hole = new Path();
                    hole.addCircle(12, 12, 3.3f, Path.Direction.CW);
                    body.op(hole, Path.Op.DIFFERENCE);
                    path.set(body);
                    break;
                }
                case IMPORT:
                    stroke = true;
                    path.moveTo(4.5f, 13);
                    path.lineTo(4.5f, 18.5f);
                    path.quadTo(4.5f, 20.5f, 6.5f, 20.5f);
                    path.lineTo(17.5f, 20.5f);
                    path.quadTo(19.5f, 20.5f, 19.5f, 18.5f);
                    path.lineTo(19.5f, 13);
                    path.moveTo(12, 3.5f);
                    path.lineTo(12, 14.5f);
                    path.moveTo(7.8f, 10.3f);
                    path.lineTo(12, 14.5f);
                    path.lineTo(16.2f, 10.3f);
                    break;
                case STOP:
                    path.addRoundRect(new RectF(5.5f, 5.5f, 18.5f, 18.5f), 2.6f, 2.6f, Path.Direction.CW);
                    break;
                case PLAY:
                    path.moveTo(7.5f, 4.8f);
                    path.lineTo(19.2f, 12);
                    path.lineTo(7.5f, 19.2f);
                    path.close();
                    break;
                case LOGS:
                    stroke = true;
                    path.addRoundRect(new RectF(5, 3, 19, 21), 2.5f, 2.5f, Path.Direction.CW);
                    for (float y = 8; y <= 16; y += 4) {
                        path.moveTo(8.5f, y);
                        path.lineTo(y == 16 ? 12.5f : 15.5f, y);
                    }
                    break;
                case REFRESH:
                    stroke = true;
                    path.addArc(new RectF(5, 5, 19, 19), -60, 290);
                    path.moveTo(15.2f, 3.2f);
                    path.lineTo(16.3f, 6.9f);
                    path.lineTo(12.6f, 7.9f);
                    break;
                case COPY:
                    stroke = true;
                    path.addRoundRect(new RectF(8.5f, 8.5f, 20, 20), 2.5f, 2.5f, Path.Direction.CW);
                    path.moveTo(15.5f, 5.5f);
                    path.quadTo(15.5f, 4, 14, 4);
                    path.lineTo(6, 4);
                    path.quadTo(4, 4, 4, 6);
                    path.lineTo(4, 14);
                    path.quadTo(4, 15.5f, 5.5f, 15.5f);
                    break;
                case CHEVRON:
                    stroke = true;
                    path.moveTo(8.5f, 4.5f);
                    path.lineTo(16, 12);
                    path.lineTo(8.5f, 19.5f);
                    break;
                case STORAGE:
                    stroke = true;
                    path.addRoundRect(new RectF(3, 6.5f, 21, 17.5f), 3, 3, Path.Direction.CW);
                    path.moveTo(16.5f, 12);
                    path.lineTo(17, 12);
                    break;
                case INFO:
                    stroke = true;
                    path.addCircle(12, 12, 9, Path.Direction.CW);
                    path.moveTo(12, 11);
                    path.lineTo(12, 16.5f);
                    path.moveTo(12, 7.6f);
                    path.lineTo(12, 7.7f);
                    break;
                case CLOSE:
                    stroke = true;
                    path.moveTo(6, 6);
                    path.lineTo(18, 18);
                    path.moveTo(18, 6);
                    path.lineTo(6, 18);
                    break;
                case BOLT:
                    path.moveTo(13.5f, 2.5f);
                    path.lineTo(5, 13.5f);
                    path.lineTo(11.2f, 13.5f);
                    path.lineTo(10.5f, 21.5f);
                    path.lineTo(19, 10.5f);
                    path.lineTo(12.8f, 10.5f);
                    path.close();
                    break;
                case DOT:
                    path.addCircle(12, 12, 6, Path.Direction.CW);
                    break;
                default:
                    break;
            }
            paint.setStyle(stroke ? Paint.Style.STROKE : Paint.Style.FILL);
        }

        @Override public void draw(Canvas c) {
            android.graphics.Rect b = getBounds();
            float s = Math.min(b.width(), b.height()) / 24f;
            c.save();
            c.translate(b.left + (b.width() - 24 * s) / 2, b.top + (b.height() - 24 * s) / 2);
            if (s != scale) {
                scale = s;
                matrix.setScale(s, s);
                path.transform(matrix, scaled);
            }
            paint.setStrokeWidth(2.0f * s);
            c.drawPath(scaled, paint);
            c.restore();
        }

        @Override public void setAlpha(int a) { paint.setAlpha(a); }
        @Override public void setColorFilter(ColorFilter f) { paint.setColorFilter(f); }
        @SuppressWarnings("deprecation")
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
        @Override public int getIntrinsicWidth() { return -1; }
        @Override public int getIntrinsicHeight() { return -1; }
    }

    /** Subtle vertical gradient used behind the viewer's control bar. */
    static Drawable barGradient(int top, int bottom) {
        return new Drawable() {
            private final Paint paint = new Paint();
            @Override public void draw(Canvas c) {
                android.graphics.Rect b = getBounds();
                paint.setShader(new LinearGradient(0, b.top, 0, b.bottom, top, bottom, Shader.TileMode.CLAMP));
                c.drawRect(b, paint);
            }
            @Override public void setAlpha(int a) { }
            @Override public void setColorFilter(ColorFilter f) { }
            @SuppressWarnings("deprecation")
            @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
        };
    }

    static FrameLayout.LayoutParams frame(int w, int h, int gravity) {
        return new FrameLayout.LayoutParams(w, h, gravity);
    }
}
