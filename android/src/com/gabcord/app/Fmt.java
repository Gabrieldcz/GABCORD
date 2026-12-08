package com.gabcord.app;

import android.graphics.Typeface;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.TextPaint;
import android.text.style.BackgroundColorSpan;
import android.text.style.ClickableSpan;
import android.text.style.ForegroundColorSpan;
import android.text.style.StrikethroughSpan;
import android.text.style.StyleSpan;
import android.text.style.TypefaceSpan;
import android.view.View;

import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Texto do chat com a mesma formatação do PC: **negrito**, *itálico*, `código`, ~~riscado~~, ||spoiler||, @menções e links. */
public final class Fmt {
    private Fmt() {}

    public interface Link {
        void open(String url);
    }

    private static final Pattern URL = Pattern.compile("(https?://|gabcord://)[^\\s<>\"]+");
    private static final Pattern MENTION = Pattern.compile("@[\\p{L}0-9_.-]+");

    public static CharSequence format(String src, boolean revealSpoilers, String myHandle, String myName, Link link) {
        SpannableStringBuilder b = new SpannableStringBuilder();
        int i = 0, n = src.length();
        while (i < n) {
            if (src.startsWith("```", i)) {
                int e = src.indexOf("```", i + 3);
                if (e > i) {
                    String code = src.substring(i + 3, e);
                    int nl = code.indexOf('\n');
                    if (nl >= 0 && nl < 16 && code.substring(0, nl).matches("[a-zA-Z0-9+#-]*")) code = code.substring(nl + 1);
                    int s = b.length();
                    b.append(code.endsWith("\n") ? code.substring(0, code.length() - 1) : code);
                    b.setSpan(new TypefaceSpan("monospace"), s, b.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                    b.setSpan(new BackgroundColorSpan(0xFF2B2D31), s, b.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                    i = e + 3;
                    continue;
                }
            }
            String[] marks = {"**", "~~", "||", "`", "*", "_"};
            boolean done = false;
            for (String m : marks) {
                if (!src.startsWith(m, i)) continue;
                if ((m.equals("*") || m.equals("_")) && (i + 1 >= n || Character.isWhitespace(src.charAt(i + 1)))) continue;
                if (m.equals("_") && i > 0 && Character.isLetterOrDigit(src.charAt(i - 1))) continue;
                int e = src.indexOf(m, i + m.length());
                if (e <= i + m.length() - 1 || e == i + m.length()) continue;
                if (m.equals("`") || !src.substring(i + m.length(), e).contains("\n") || m.equals("||")) {
                    String inner = src.substring(i + m.length(), e);
                    int s = b.length();
                    if (m.equals("`")) {
                        b.append(inner);
                        b.setSpan(new TypefaceSpan("monospace"), s, b.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                        b.setSpan(new BackgroundColorSpan(0xFF2B2D31), s, b.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                    } else if (m.equals("||")) {
                        if (revealSpoilers) {
                            b.append(format(inner, true, myHandle, myName, link));
                            b.setSpan(new BackgroundColorSpan(0xFF3A3C42), s, b.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                        } else {
                            StringBuilder hid = new StringBuilder();
                            for (int k = 0; k < Math.min(inner.length(), 40); k++) hid.append(inner.charAt(k) == '\n' ? '\n' : '█');
                            b.append(hid);
                            b.setSpan(new ForegroundColorSpan(0xFF1E1F22), s, b.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                            b.setSpan(new BackgroundColorSpan(0xFF1E1F22), s, b.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                        }
                    } else {
                        b.append(format(inner, revealSpoilers, myHandle, myName, link));
                        Object span = m.equals("**") ? new StyleSpan(Typeface.BOLD)
                                : m.equals("~~") ? new StrikethroughSpan() : new StyleSpan(Typeface.ITALIC);
                        b.setSpan(span, s, b.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                    }
                    i = e + m.length();
                    done = true;
                    break;
                }
            }
            if (done) continue;
            // texto comum até a próxima marca
            int next = n;
            for (String m : new String[]{"```", "**", "~~", "||", "`", "*", "_"}) {
                int k = src.indexOf(m, i + 1);
                if (k >= 0 && k < next) next = k;
            }
            plain(b, src.substring(i, next), myHandle, myName, link);
            i = next;
        }
        return b;
    }

    private static void plain(SpannableStringBuilder b, String s, String myHandle, String myName, Link link) {
        int base = b.length();
        b.append(s);
        Matcher u = URL.matcher(s);
        while (u.find()) {
            final String url = u.group();
            b.setSpan(new ClickableSpan() {
                @Override
                public void onClick(View w) { if (link != null) link.open(url); }

                @Override
                public void updateDrawState(TextPaint ds) {
                    ds.setColor(0xFF00A8FC);
                    ds.setUnderlineText(false);
                }
            }, base + u.start(), base + u.end(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        }
        Matcher m = MENTION.matcher(s);
        while (m.find()) {
            if (m.start() > 0 && !Character.isWhitespace(s.charAt(m.start() - 1)) && s.charAt(m.start() - 1) != '(') continue;
            String who = m.group().substring(1).toLowerCase();
            boolean me = who.equals("everyone") || who.equals("here") || (myHandle != null && who.equals(myHandle.toLowerCase()))
                    || (myName != null && who.equals(myName.toLowerCase()));
            b.setSpan(new BackgroundColorSpan(me ? 0x55F0B232 : 0x405865F2), base + m.start(), base + m.end(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            b.setSpan(new ForegroundColorSpan(me ? 0xFFFFE08A : 0xFFC9CDFB), base + m.start(), base + m.end(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        }
    }

    public static String reactionGlyph(String id) {
        switch (id) {
            case "like": return "👍";
            case "fire": return "🔥";
            case "heart": return "❤️";
            case "star": return "⭐";
            case "check": return "✅";
            case "gg": return "GG";
            default: return id;
        }
    }

    public static final String[] REACTIONS = {"like", "fire", "heart", "star", "check", "gg"};

    public static String size(long b) {
        if (b < 1024) return b + " B";
        if (b < 1024 * 1024) return String.format("%.1f KB", b / 1024.0);
        return String.format("%.1f MB", b / (1024.0 * 1024));
    }
}
