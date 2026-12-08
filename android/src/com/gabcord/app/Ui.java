package com.gabcord.app;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Bitmap;
import android.graphics.BitmapShader;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.text.InputType;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;

/** Visual do app (cores do PC) e atalhos para montar telas sem XML. */
public final class Ui {
    private Ui() {}

    public static final int BG = 0xFF111214, PANEL = 0xFF1A1B1E, CARD = 0xFF232428, CARD2 = 0xFF2B2D31, LINE = 0xFF2E3035;
    public static final int TEXT = 0xFFF2F3F5, MUTED = 0xFF9EA2AA, FAINT = 0xFF6C7079;
    public static final int ACCENT = 0xFFE0393E, GREEN = 0xFF23A55A, YELLOW = 0xFFF0B232, RED = 0xFFDA373C, BLUE = 0xFF5B8CFF;

    public static float density = 3f;

    public static int dp(float v) { return Math.round(v * density); }

    public static GradientDrawable round(int color, float radiusDp) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(color);
        g.setCornerRadius(dp(radiusDp));
        return g;
    }

    public static GradientDrawable roundStroke(int color, float radiusDp, int stroke, float strokeDp) {
        GradientDrawable g = round(color, radiusDp);
        g.setStroke(dp(strokeDp), stroke);
        return g;
    }

    public static Drawable ripple(Drawable content, int mask) {
        return new RippleDrawable(ColorStateList.valueOf(0x33FFFFFF), content, mask == 0 ? null : round(mask, 12));
    }

    public static void clickable(View v, int bg, float radius) {
        v.setBackground(ripple(round(bg, radius), 0xFFFFFFFF));
        v.setClickable(true);
        v.setFocusable(true);
    }

    public static TextView text(Context c, String s, float sp, int color) {
        TextView t = new TextView(c);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        return t;
    }

    public static TextView bold(Context c, String s, float sp, int color) {
        TextView t = text(c, s, sp, color);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        return t;
    }

    public static TextView button(Context c, String s, int bg) {
        TextView b = bold(c, s, 15, Color.WHITE);
        b.setGravity(Gravity.CENTER);
        b.setPadding(dp(18), dp(13), dp(18), dp(13));
        clickable(b, bg, 10);
        return b;
    }

    /** Botão redondo de ícone (texto/emoji). */
    public static TextView roundButton(Context c, String glyph, int bg, int sizeDp) {
        TextView b = text(c, glyph, 20, Color.WHITE);
        b.setGravity(Gravity.CENTER);
        GradientDrawable g = new GradientDrawable();
        g.setShape(GradientDrawable.OVAL);
        g.setColor(bg);
        b.setBackground(new RippleDrawable(ColorStateList.valueOf(0x44FFFFFF), g, null));
        b.setClickable(true);
        b.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        return b;
    }

    public static void setRoundBg(View v, int color) {
        GradientDrawable g = new GradientDrawable();
        g.setShape(GradientDrawable.OVAL);
        g.setColor(color);
        v.setBackground(new RippleDrawable(ColorStateList.valueOf(0x44FFFFFF), g, null));
    }

    public static EditText input(Context c, String hint, int type) {
        EditText e = new EditText(c);
        e.setHint(hint);
        e.setHintTextColor(FAINT);
        e.setTextColor(TEXT);
        e.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        e.setInputType(type == 0 ? InputType.TYPE_CLASS_TEXT : type);
        e.setBackground(round(CARD, 10));
        e.setPadding(dp(14), dp(12), dp(14), dp(12));
        e.setSingleLine(type != (InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_CAP_SENTENCES));
        return e;
    }

    public static LinearLayout col(Context c) {
        LinearLayout l = new LinearLayout(c);
        l.setOrientation(LinearLayout.VERTICAL);
        return l;
    }

    public static LinearLayout row(Context c) {
        LinearLayout l = new LinearLayout(c);
        l.setOrientation(LinearLayout.HORIZONTAL);
        l.setGravity(Gravity.CENTER_VERTICAL);
        return l;
    }

    public static LinearLayout.LayoutParams lp(int w, int h) { return new LinearLayout.LayoutParams(w, h); }

    public static LinearLayout.LayoutParams lpm(int w, int h, int l, int t, int r, int b) {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(w, h);
        p.setMargins(dp(l), dp(t), dp(r), dp(b));
        return p;
    }

    public static LinearLayout.LayoutParams weight(float w) {
        return new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, w);
    }

    public static final int MATCH = ViewGroup.LayoutParams.MATCH_PARENT, WRAP = ViewGroup.LayoutParams.WRAP_CONTENT;

    /** Cor da pessoa (accent_color ARGB do perfil) com fallback. */
    public static int personColor(int argb, long seed) {
        if ((argb & 0xFF000000) != 0 && (argb & 0xFFFFFF) != 0) return argb | 0xFF000000;
        int[] pal = {0xFFE0393E, 0xFF5B8CFF, 0xFF23A55A, 0xFFF0B232, 0xFFB45BFF, 0xFF1ABC9C, 0xFFE67E22};
        return pal[(int) ((seed & 0x7fffffff) % pal.length)];
    }

    /** Avatar redondo: foto, ou a inicial sobre a cor da pessoa. */
    public static Bitmap avatar(Bitmap photo, String name, int color, int px) {
        Bitmap out = Bitmap.createBitmap(px, px, Bitmap.Config.ARGB_8888);
        Canvas cv = new Canvas(out);
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        if (photo != null) {
            float s = Math.max(px / (float) photo.getWidth(), px / (float) photo.getHeight());
            BitmapShader sh = new BitmapShader(photo, Shader.TileMode.CLAMP, Shader.TileMode.CLAMP);
            android.graphics.Matrix m = new android.graphics.Matrix();
            m.setScale(s, s);
            m.postTranslate((px - photo.getWidth() * s) / 2f, (px - photo.getHeight() * s) / 2f);
            sh.setLocalMatrix(m);
            p.setShader(sh);
            cv.drawOval(new RectF(0, 0, px, px), p);
        } else {
            p.setColor(color);
            cv.drawOval(new RectF(0, 0, px, px), p);
            p.setColor(Color.WHITE);
            p.setTextSize(px * 0.44f);
            p.setTypeface(Typeface.DEFAULT_BOLD);
            p.setTextAlign(Paint.Align.CENTER);
            String ini = name == null || name.isEmpty() ? "?" : name.substring(0, Character.charCount(name.codePointAt(0))).toUpperCase();
            Paint.FontMetrics fm = p.getFontMetrics();
            cv.drawText(ini, px / 2f, px / 2f - (fm.ascent + fm.descent) / 2f, p);
        }
        return out;
    }

    public static String time(long ms) {
        java.util.Calendar now = java.util.Calendar.getInstance();
        java.util.Calendar c = java.util.Calendar.getInstance();
        c.setTimeInMillis(ms);
        String hm = String.format("%02d:%02d", c.get(java.util.Calendar.HOUR_OF_DAY), c.get(java.util.Calendar.MINUTE));
        if (now.get(java.util.Calendar.YEAR) == c.get(java.util.Calendar.YEAR)
                && now.get(java.util.Calendar.DAY_OF_YEAR) == c.get(java.util.Calendar.DAY_OF_YEAR)) return "Hoje às " + hm;
        now.add(java.util.Calendar.DAY_OF_YEAR, -1);
        if (now.get(java.util.Calendar.YEAR) == c.get(java.util.Calendar.YEAR)
                && now.get(java.util.Calendar.DAY_OF_YEAR) == c.get(java.util.Calendar.DAY_OF_YEAR)) return "Ontem às " + hm;
        return String.format("%02d/%02d/%04d %s", c.get(java.util.Calendar.DAY_OF_MONTH), c.get(java.util.Calendar.MONTH) + 1,
                c.get(java.util.Calendar.YEAR), hm);
    }
}
