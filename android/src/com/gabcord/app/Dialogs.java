package com.gabcord.app;

import android.app.AlertDialog;
import android.content.Context;
import android.text.InputType;
import android.widget.EditText;
import android.widget.FrameLayout;

/** Caixas de diálogo no tema escuro. */
public final class Dialogs {
    private Dialogs() {}

    public interface Text {
        void onText(String s);
    }

    public interface Pick {
        void onPick(int index);
    }

    private static AlertDialog.Builder b(Context c) {
        return new AlertDialog.Builder(c, android.R.style.Theme_Material_Dialog_Alert);
    }

    public static void confirm(Context c, String title, String msg, String ok, Runnable yes) {
        b(c).setTitle(title).setMessage(msg).setPositiveButton(ok, (d, w) -> yes.run()).setNegativeButton("Cancelar", null).show();
    }

    public static void info(Context c, String title, String msg) {
        b(c).setTitle(title).setMessage(msg).setPositiveButton("OK", null).show();
    }

    public static void menu(Context c, String title, String[] items, Pick p) {
        AlertDialog.Builder x = b(c);
        if (title != null) x.setTitle(title);
        x.setItems(items, (d, w) -> p.onPick(w)).show();
    }

    public static void input(Context c, String title, String initial, String hint, boolean multi, Text t) {
        EditText e = Ui.input(c, hint, multi ? (InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_CAP_SENTENCES) : 0);
        e.setText(initial);
        e.setSelection(e.getText().length());
        FrameLayout f = new FrameLayout(c);
        f.setPadding(Ui.dp(20), Ui.dp(8), Ui.dp(20), 0);
        f.addView(e);
        AlertDialog d = b(c).setTitle(title).setView(f).setPositiveButton("Salvar", (dd, w) -> t.onText(e.getText().toString()))
                .setNegativeButton("Cancelar", null).create();
        d.show();
        e.requestFocus();
        if (d.getWindow() != null) d.getWindow().setSoftInputMode(android.view.WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE);
    }
}
