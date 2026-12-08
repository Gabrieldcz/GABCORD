package com.gabcord.app;

import android.view.View;

/** Uma tela do app (montada em código, sem XML). */
public abstract class Screen implements Hub.View {
    protected final MainActivity act;
    protected final Hub hub;
    private View root;

    protected Screen(MainActivity a) {
        act = a;
        hub = a.hub;
    }

    public final View view() {
        if (root == null) root = build();
        return root;
    }

    protected abstract View build();

    /** A tela apareceu (está no topo). */
    public void onShow() {}

    /** A tela saiu do topo. */
    public void onHide() {}

    /** Botão voltar: true se tratou. */
    public boolean onBack() { return false; }

    @Override
    public void onHubChanged(String what, Object arg) {}
}
