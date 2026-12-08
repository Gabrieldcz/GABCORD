package com.gabcord.app;

import android.graphics.Bitmap;
import android.graphics.Matrix;
import android.graphics.RectF;
import android.view.GestureDetector;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import com.gabcord.core.Model;

/** Imagem em tela cheia: mostra a miniatura na hora, baixa a original e deixa dar zoom com dois dedos. */
public final class ImageScreen extends Screen {
    private final Model.Attachment att;
    private ImageView img;
    private ProgressBar busy;
    private final Matrix m = new Matrix();
    private Bitmap shown;
    private java.io.File full;

    public ImageScreen(MainActivity a, Model.Attachment att) {
        super(a);
        this.att = att;
    }

    @Override
    protected View build() {
        FrameLayout f = new FrameLayout(act);
        f.setBackgroundColor(0xFF000000);
        img = new ImageView(act);
        img.setScaleType(ImageView.ScaleType.MATRIX);
        f.addView(img, new FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH));
        busy = new ProgressBar(act);
        f.addView(busy, new FrameLayout.LayoutParams(Ui.dp(40), Ui.dp(40), Gravity.CENTER));
        LinearLayout top = Ui.row(act);
        top.setBackgroundColor(0x99000000);
        top.setPadding(Ui.dp(4), Ui.dp(6), Ui.dp(8), Ui.dp(6));
        TextView back = Ui.text(act, "‹", 34, Ui.TEXT);
        back.setPadding(Ui.dp(14), 0, Ui.dp(14), Ui.dp(4));
        back.setOnClickListener(v -> act.pop());
        top.addView(back);
        TextView name = Ui.text(act, att.filename + "  ·  " + Fmt.size(att.size), 14, Ui.TEXT);
        name.setSingleLine(true);
        top.addView(name, Ui.weight(1));
        TextView share = Ui.text(act, "Abrir", 15, Ui.BLUE);
        share.setPadding(Ui.dp(12), Ui.dp(8), Ui.dp(12), Ui.dp(8));
        share.setOnClickListener(v -> {
            if (full != null) FilesProvider.open(act, full, att.mime);
            else act.toast("Ainda baixando...");
        });
        top.addView(share);
        f.addView(top, new FrameLayout.LayoutParams(Ui.MATCH, Ui.WRAP, Gravity.TOP));
        Bitmap th = hub.bitmap(att.thumbHash, 600);
        if (th != null) setBitmap(th);
        Transfers.download(hub, att.fileId, att.filename, (file, err) -> {
            busy.setVisibility(View.GONE);
            if (err != null) {
                act.toast(err);
                return;
            }
            full = file;
            hub.bg.execute(() -> {
                Bitmap b = Hub.decodeScaled(file.getPath(), 2048);
                hub.main.post(() -> { if (b != null) setBitmap(b); });
            });
        });
        ScaleGestureDetector sg = new ScaleGestureDetector(act, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
            @Override
            public boolean onScale(ScaleGestureDetector d) {
                m.postScale(d.getScaleFactor(), d.getScaleFactor(), d.getFocusX(), d.getFocusY());
                img.setImageMatrix(m);
                return true;
            }
        });
        GestureDetector gd = new GestureDetector(act, new GestureDetector.SimpleOnGestureListener() {
            @Override
            public boolean onScroll(MotionEvent e1, MotionEvent e2, float dx, float dy) {
                m.postTranslate(-dx, -dy);
                img.setImageMatrix(m);
                return true;
            }

            @Override
            public boolean onDoubleTap(MotionEvent e) {
                fit();
                return true;
            }
        });
        img.setOnTouchListener((v, e) -> {
            sg.onTouchEvent(e);
            if (!sg.isInProgress()) gd.onTouchEvent(e);
            return true;
        });
        return f;
    }

    private void setBitmap(Bitmap b) {
        shown = b;
        img.setImageBitmap(b);
        img.post(this::fit);
    }

    private void fit() {
        if (shown == null || img.getWidth() == 0) return;
        m.setRectToRect(new RectF(0, 0, shown.getWidth(), shown.getHeight()), new RectF(0, 0, img.getWidth(), img.getHeight()),
                Matrix.ScaleToFit.CENTER);
        img.setImageMatrix(m);
    }

    @Override
    public void onShow() { act.getWindow().setStatusBarColor(0xFF000000); }

    @Override
    public void onHide() { act.getWindow().setStatusBarColor(Ui.PANEL); }
}
