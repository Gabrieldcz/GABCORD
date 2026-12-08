package com.gabcord.app;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.graphics.Bitmap;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.text.method.LinkMovementMethod;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AbsListView;
import android.widget.BaseAdapter;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ProgressBar;
import android.widget.TextView;

import com.gabcord.core.GabcordClient;
import com.gabcord.core.Model;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/** Chat de um canal de texto: mensagens com formatação, imagens, arquivos, enquetes, reações, respostas e edição. */
public final class ChatScreen extends Screen {
    private final long guildId, channelId;
    private ListView listView;
    private final Adapter adapter = new Adapter();
    private List<Model.Message> msgs = new ArrayList<>();
    private EditText input;
    private TextView sendBtn, typingView, modeText, uploadView;
    private LinearLayout modeBar;
    private CallBar callBar;
    private long replyTo, editing;
    private final Set<Long> revealed = new HashSet<>();
    private boolean refreshQueued;

    public ChatScreen(MainActivity a, long guildId, long channelId) {
        super(a);
        this.guildId = guildId;
        this.channelId = channelId;
    }

    @Override
    protected View build() {
        LinearLayout c = Ui.col(act);
        c.setBackgroundColor(Ui.BG);
        Model.Channel ch = hub.channel(channelId);
        // topo
        LinearLayout top = Ui.row(act);
        top.setBackgroundColor(Ui.PANEL);
        top.setPadding(Ui.dp(4), Ui.dp(8), Ui.dp(8), Ui.dp(8));
        TextView back = Ui.text(act, "‹", 34, Ui.TEXT);
        back.setPadding(Ui.dp(14), 0, Ui.dp(14), Ui.dp(4));
        back.setOnClickListener(v -> act.pop());
        top.addView(back);
        LinearLayout tt = Ui.col(act);
        TextView name = Ui.bold(act, "# " + (ch != null ? ch.name : ""), 18, Ui.TEXT);
        name.setSingleLine(true);
        tt.addView(name);
        if (ch != null && !ch.topic.isEmpty()) {
            TextView topic = Ui.text(act, ch.topic, 12, Ui.MUTED);
            topic.setSingleLine(true);
            tt.addView(topic);
        }
        top.addView(tt, Ui.weight(1));
        TextView pins = Ui.roundButton(act, "📌", Ui.CARD, 40);
        pins.setOnClickListener(v -> showPins());
        top.addView(pins, Ui.lpm(Ui.dp(40), Ui.dp(40), 4, 0, 0, 0));
        c.addView(top, Ui.lp(Ui.MATCH, Ui.WRAP));

        listView = new ListView(act);
        listView.setDivider(null);
        listView.setStackFromBottom(true);
        listView.setTranscriptMode(AbsListView.TRANSCRIPT_MODE_NORMAL);
        listView.setSelector(new android.graphics.drawable.ColorDrawable(0));
        listView.setCacheColorHint(0);
        listView.setPadding(0, Ui.dp(6), 0, Ui.dp(6));
        listView.setClipToPadding(false);
        listView.setAdapter(adapter);
        listView.setOnScrollListener(new AbsListView.OnScrollListener() {
            @Override
            public void onScrollStateChanged(AbsListView v, int s) {}

            @Override
            public void onScroll(AbsListView v, int first, int visible, int total) {
                if (first == 0 && total > 0 && visible < total) {
                    GabcordClient cl = hub.client;
                    if (cl != null && cl.hasMoreHistory(channelId)) cl.fetchOlder(guildId, channelId);
                }
            }
        });
        c.addView(listView, new LinearLayout.LayoutParams(Ui.MATCH, 0, 1));

        typingView = Ui.text(act, "", 12, Ui.MUTED);
        typingView.setPadding(Ui.dp(16), Ui.dp(2), Ui.dp(16), Ui.dp(2));
        typingView.setVisibility(View.GONE);
        c.addView(typingView);
        uploadView = Ui.text(act, "", 12, Ui.BLUE);
        uploadView.setPadding(Ui.dp(16), Ui.dp(2), Ui.dp(16), Ui.dp(2));
        uploadView.setVisibility(View.GONE);
        c.addView(uploadView);

        modeBar = Ui.row(act);
        modeBar.setBackgroundColor(Ui.CARD);
        modeBar.setPadding(Ui.dp(14), Ui.dp(6), Ui.dp(6), Ui.dp(6));
        modeText = Ui.text(act, "", 13, Ui.MUTED);
        modeText.setSingleLine(true);
        modeBar.addView(modeText, Ui.weight(1));
        TextView x = Ui.text(act, "✕", 16, Ui.MUTED);
        x.setPadding(Ui.dp(10), Ui.dp(4), Ui.dp(10), Ui.dp(4));
        x.setOnClickListener(v -> clearMode());
        modeBar.addView(x);
        modeBar.setVisibility(View.GONE);
        c.addView(modeBar, Ui.lp(Ui.MATCH, Ui.WRAP));

        LinearLayout bar = Ui.row(act);
        bar.setBackgroundColor(Ui.PANEL);
        bar.setPadding(Ui.dp(8), Ui.dp(8), Ui.dp(8), Ui.dp(8));
        bar.setGravity(Gravity.BOTTOM);
        TextView attach = Ui.roundButton(act, "+", Ui.CARD2, 42);
        attach.setOnClickListener(v -> act.pickFile("*/*", uri -> Transfers.upload(hub, guildId, channelId, uri, "")));
        bar.addView(attach, Ui.lpm(Ui.dp(42), Ui.dp(42), 0, 0, 8, 0));
        input = Ui.input(act, "Conversar em #" + (ch != null ? ch.name : ""),
                InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_CAP_SENTENCES);
        input.setMaxLines(6);
        input.setBackground(Ui.round(Ui.CARD, 21));
        input.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int a, int b, int c) {}

            public void onTextChanged(CharSequence s, int a, int b, int c) {}

            public void afterTextChanged(Editable e) {
                boolean has = e.toString().trim().length() > 0;
                sendBtn.setAlpha(has ? 1f : 0.4f);
                GabcordClient cl = hub.client;
                if (has && editing == 0 && cl != null) cl.typing(guildId, channelId);
            }
        });
        bar.addView(input, new LinearLayout.LayoutParams(0, Ui.WRAP, 1));
        sendBtn = Ui.roundButton(act, "➤", Ui.ACCENT, 42);
        sendBtn.setAlpha(0.4f);
        sendBtn.setOnClickListener(v -> send());
        bar.addView(sendBtn, Ui.lpm(Ui.dp(42), Ui.dp(42), 8, 0, 0, 0));
        c.addView(bar, Ui.lp(Ui.MATCH, Ui.WRAP));
        callBar = new CallBar(act);
        c.addView(callBar.view, Ui.lp(Ui.MATCH, Ui.WRAP));
        reload(true);
        return c;
    }

    @Override
    public void onShow() {
        hub.currentGuildId = guildId;
        hub.currentChannelId = channelId;
        hub.unread.remove(channelId);
        hub.mentioned.remove(channelId);
        reload(false);
        callBar.update();
        GabcordClient c = hub.client;
        if (c != null && c.messages(channelId).isEmpty()) c.fetchHistory(guildId, channelId, 0);
    }

    @Override
    public void onHide() {
        if (hub.currentChannelId == channelId) hub.currentChannelId = 0;
    }

    @Override
    public boolean onBack() {
        if (replyTo != 0 || editing != 0) {
            clearMode();
            return true;
        }
        return false;
    }

    @Override
    public void onHubChanged(String what, Object arg) {
        switch (what) {
            case "messages":
                if (arg instanceof Long && (Long) arg == channelId) queueReload();
                break;
            case "media":
            case "state":
                queueReload();
                break;
            case "typing":
                if (arg instanceof Long && (Long) arg == channelId) updateTyping();
                break;
            case "call":
            case "conn":
                callBar.update();
                break;
            case "upload":
                if (arg == null) uploadView.setVisibility(View.GONE);
                else {
                    Object[] a = (Object[]) arg;
                    uploadView.setVisibility(View.VISIBLE);
                    uploadView.setText("Enviando arquivo... " + a[1] + "%");
                }
                break;
            default:
                break;
        }
    }

    private void queueReload() {
        if (refreshQueued) return;
        refreshQueued = true;
        hub.main.postDelayed(() -> {
            refreshQueued = false;
            reload(false);
        }, 60);
    }

    private void reload(boolean first) {
        GabcordClient c = hub.client;
        List<Model.Message> nm = c == null ? new ArrayList<Model.Message>() : c.messages(channelId);
        // carregou mensagens antigas no topo: mantém a posição de leitura
        int addedOnTop = 0;
        if (!msgs.isEmpty() && !nm.isEmpty() && nm.get(0).id != msgs.get(0).id) {
            long oldFirst = msgs.get(0).id;
            for (Model.Message m : nm) {
                if (m.id == oldFirst) break;
                addedOnTop++;
            }
            if (addedOnTop == nm.size()) addedOnTop = 0;
        }
        int firstPos = listView.getFirstVisiblePosition();
        View fv = listView.getChildAt(0);
        int offset = fv == null ? 0 : fv.getTop();
        boolean atBottom = listView.getLastVisiblePosition() >= msgs.size() - 2;
        msgs = nm;
        adapter.notifyDataSetChanged();
        if (addedOnTop > 0 && !atBottom) listView.setSelectionFromTop(firstPos + addedOnTop, offset);
        if (hub.appVisible) hub.unread.remove(channelId);
        updateTyping();
    }

    private void updateTyping() {
        List<String> names = hub.typingNames(channelId);
        if (names.isEmpty()) {
            typingView.setVisibility(View.GONE);
            return;
        }
        typingView.setVisibility(View.VISIBLE);
        typingView.setText(names.size() == 1 ? names.get(0) + " está digitando..."
                : names.size() == 2 ? names.get(0) + " e " + names.get(1) + " estão digitando..." : "Várias pessoas estão digitando...");
    }

    private void send() {
        String t = input.getText().toString().trim();
        if (t.isEmpty()) return;
        if (t.length() > 2000) {
            act.toast("A mensagem passou de 2000 caracteres.");
            return;
        }
        GabcordClient c = hub.client;
        boolean ok;
        if (editing != 0) ok = c != null && c.editMessage(guildId, channelId, editing, t);
        else ok = c != null && c.sendMessage(guildId, channelId, t, replyTo);
        if (!ok) {
            act.toast("Sem conexão: a mensagem não saiu. Tente de novo quando reconectar.");
            return;
        }
        input.setText("");
        clearMode();
        listView.setSelection(Math.max(0, msgs.size() - 1));
    }

    private void clearMode() {
        replyTo = 0;
        if (editing != 0) input.setText("");
        editing = 0;
        modeBar.setVisibility(View.GONE);
    }

    private void startReply(Model.Message m) {
        editing = 0;
        replyTo = m.id;
        modeText.setText("Respondendo a " + m.authorName);
        modeBar.setVisibility(View.VISIBLE);
        focusInput();
    }

    private void startEdit(Model.Message m) {
        replyTo = 0;
        editing = m.id;
        modeText.setText("Editando mensagem");
        modeBar.setVisibility(View.VISIBLE);
        input.setText(m.content);
        input.setSelection(input.getText().length());
        focusInput();
    }

    private void focusInput() {
        input.requestFocus();
        ((android.view.inputmethod.InputMethodManager) act.getSystemService(Context.INPUT_METHOD_SERVICE)).showSoftInput(input, 0);
    }

    private boolean mine(Model.Message m) {
        GabcordClient c = hub.client;
        return c != null && m.authorAccountId != 0 && m.authorAccountId == c.selfAccountId();
    }

    private void messageMenu(Model.Message m) {
        if (m.isSystem) return;
        List<String> items = new ArrayList<>();
        List<Runnable> acts = new ArrayList<>();
        GabcordClient c = hub.client;
        items.add("Responder");
        acts.add(() -> startReply(m));
        items.add("Reagir");
        acts.add(() -> reactMenu(m));
        if (!m.content.isEmpty()) {
            items.add("Copiar texto");
            acts.add(() -> {
                ((ClipboardManager) act.getSystemService(Context.CLIPBOARD_SERVICE)).setPrimaryClip(ClipData.newPlainText("mensagem", m.content));
                act.toast("Copiado.");
            });
        }
        if (mine(m) && !m.content.isEmpty() && !isPoll(m.content)) {
            items.add("Editar");
            acts.add(() -> startEdit(m));
        }
        items.add(m.pinned ? "Desafixar" : "Fixar");
        acts.add(() -> { if (c != null) c.pinMessage(guildId, channelId, m.id, !m.pinned); });
        items.add("Apagar");
        acts.add(() -> Dialogs.confirm(act, "Apagar mensagem", "Tem certeza? Isso não dá para desfazer.", "Apagar",
                () -> { if (c != null) c.deleteMessage(guildId, channelId, m.id); }));
        Dialogs.menu(act, null, items.toArray(new String[0]), i -> acts.get(i).run());
    }

    private void reactMenu(Model.Message m) {
        String[] labels = new String[Fmt.REACTIONS.length];
        String[] names = {"Curti", "Fogo", "Amei", "Estrela", "Feito", "GG"};
        for (int i = 0; i < labels.length; i++) labels[i] = Fmt.reactionGlyph(Fmt.REACTIONS[i]) + "  " + names[i];
        Dialogs.menu(act, "Reagir", labels, i -> {
            GabcordClient c = hub.client;
            if (c != null) c.toggleReaction(guildId, channelId, m.id, Fmt.REACTIONS[i]);
        });
    }

    private void showPins() {
        List<Model.Message> pinned = new ArrayList<>();
        for (Model.Message m : msgs) if (m.pinned) pinned.add(m);
        if (pinned.isEmpty()) {
            Dialogs.info(act, "Mensagens fixadas", "Nenhuma mensagem fixada nas mensagens carregadas deste canal.");
            return;
        }
        String[] items = new String[pinned.size()];
        for (int i = 0; i < items.length; i++) {
            Model.Message m = pinned.get(i);
            String t = m.content.isEmpty() ? "(arquivo)" : m.content;
            items[i] = m.authorName + ": " + (t.length() > 90 ? t.substring(0, 90) + "..." : t);
        }
        Dialogs.menu(act, "Mensagens fixadas", items, i -> {
            int idx = msgs.indexOf(pinned.get(i));
            if (idx >= 0) listView.setSelection(idx);
        });
    }

    static boolean isPoll(String c) { return c.startsWith("/enquete ") && c.indexOf('|') > 0; }

    // ===================================================================================== lista
    private final class Adapter extends BaseAdapter {
        @Override
        public int getCount() { return msgs.size(); }

        @Override
        public Object getItem(int p) { return msgs.get(p); }

        @Override
        public long getItemId(int p) { return msgs.get(p).id; }

        @Override
        public boolean hasStableIds() { return true; }

        @Override
        public View getView(int pos, View convert, ViewGroup parent) {
            Holder h = convert != null ? (Holder) convert.getTag() : new Holder();
            Model.Message m = msgs.get(pos);
            Model.Message prev = pos > 0 ? msgs.get(pos - 1) : null;
            boolean grouped = prev != null && !prev.isSystem && !m.isSystem && prev.authorAccountId == m.authorAccountId
                    && prev.authorName.equals(m.authorName) && m.timestampMs - prev.timestampMs < 7 * 60_000L && m.replyToId == 0;
            h.bind(m, grouped);
            return h.root;
        }
    }

    private final class Holder {
        final LinearLayout root, body, extras;
        final ImageView avatar;
        final LinearLayout head;
        final TextView name, time, reply, text;
        Model.Message cur;

        Holder() {
            root = Ui.row(act);
            root.setGravity(Gravity.TOP);
            root.setPadding(Ui.dp(14), Ui.dp(2), Ui.dp(14), Ui.dp(2));
            root.setLayoutParams(new AbsListView.LayoutParams(Ui.MATCH, Ui.WRAP));
            root.setTag(this);
            avatar = new ImageView(act);
            root.addView(avatar, Ui.lpm(Ui.dp(40), Ui.dp(40), 0, 4, 12, 0));
            body = Ui.col(act);
            root.addView(body, new LinearLayout.LayoutParams(0, Ui.WRAP, 1));
            reply = Ui.text(act, "", 12, Ui.MUTED);
            reply.setSingleLine(true);
            body.addView(reply);
            head = Ui.row(act);
            name = Ui.bold(act, "", 15, Ui.TEXT);
            name.setSingleLine(true);
            time = Ui.text(act, "", 11, Ui.FAINT);
            head.addView(name, new LinearLayout.LayoutParams(0, Ui.WRAP, 1));
            head.addView(time, Ui.lpm(Ui.WRAP, Ui.WRAP, 8, 0, 0, 0));
            body.addView(head);
            text = Ui.text(act, "", 15, 0xFFDBDEE1);
            text.setLineSpacing(0, 1.1f);
            text.setMovementMethod(LinkMovementMethod.getInstance());
            body.addView(text);
            extras = Ui.col(act);
            body.addView(extras);
            View.OnLongClickListener lc = v -> {
                if (cur != null) messageMenu(cur);
                return true;
            };
            root.setOnLongClickListener(lc);
            text.setOnLongClickListener(lc);
            text.setOnClickListener(v -> {
                if (cur != null && cur.content.contains("||") && revealed.add(cur.id)) adapter.notifyDataSetChanged();
            });
        }

        void bind(Model.Message m, boolean grouped) {
            cur = m;
            GabcordClient c = hub.client;
            Model.Peer me = c != null ? c.self() : null;
            root.setPadding(Ui.dp(14), Ui.dp(grouped ? 1 : 10), Ui.dp(14), Ui.dp(1));
            root.setBackgroundColor(hub.mentionsMe(m.content) && !mine(m) ? 0x1AF0B232 : 0);
            if (grouped) {
                avatar.setVisibility(View.INVISIBLE);
                avatar.getLayoutParams().height = 1;
                head.setVisibility(View.GONE);
            } else {
                avatar.setVisibility(View.VISIBLE);
                avatar.getLayoutParams().height = Ui.dp(40);
                head.setVisibility(View.VISIBLE);
                Model.Peer author = findAuthor(m);
                Bitmap av = author != null ? hub.avatarFor(author, Ui.dp(40))
                        : hub.avatarCached(null, m.authorName, Ui.personColor(m.authorColor, m.authorAccountId), Ui.dp(40), "");
                avatar.setImageBitmap(av);
                name.setText(m.isSystem ? "GABCORD" : m.authorName);
                int col = Ui.personColor(m.authorColor, m.authorAccountId);
                name.setTextColor((m.authorColor & 0xFFFFFF) != 0 ? col : Ui.TEXT);
                time.setText(Ui.time(m.timestampMs) + (m.pinned ? "  📌" : ""));
            }
            if (m.replyToId != 0 && !m.replyAuthor.isEmpty()) {
                reply.setVisibility(View.VISIBLE);
                reply.setText("↪ " + m.replyAuthor + ": " + m.replyPreview);
            } else {
                reply.setVisibility(View.GONE);
            }
            extras.removeAllViews();
            if (isPoll(m.content)) {
                text.setVisibility(View.GONE);
                extras.addView(pollView(m));
            } else if (m.content.isEmpty()) {
                text.setVisibility(View.GONE);
            } else {
                text.setVisibility(View.VISIBLE);
                CharSequence f = Fmt.format(m.content, revealed.contains(m.id), me != null ? me.handle : "", me != null ? me.username : "", act::openUrl);
                if (m.edited) {
                    android.text.SpannableStringBuilder sb = new android.text.SpannableStringBuilder(f);
                    int s = sb.length();
                    sb.append("  (editada)");
                    sb.setSpan(new android.text.style.ForegroundColorSpan(Ui.FAINT), s, sb.length(), 0);
                    sb.setSpan(new android.text.style.RelativeSizeSpan(0.75f), s, sb.length(), 0);
                    f = sb;
                }
                text.setText(f);
                text.setTextColor(m.isSystem ? Ui.MUTED : 0xFFDBDEE1);
            }
            for (Model.Attachment a : m.attachments) extras.addView(attachmentView(a));
            if (!m.reactions.isEmpty() && !isPoll(m.content)) extras.addView(reactionsView(m));
        }
    }

    private Model.Peer findAuthor(Model.Message m) {
        GabcordClient c = hub.client;
        if (c == null) return null;
        Model.Peer p = c.peer(m.authorId);
        if (p != null && (m.authorAccountId == 0 || p.accountId == m.authorAccountId)) return p;
        if (m.authorAccountId != 0) for (Model.Peer x : c.peers()) if (x.accountId == m.authorAccountId) return x;
        return null;
    }

    private View attachmentView(Model.Attachment a) {
        if (a.isImage && !a.thumbHash.isEmpty()) {
            ImageView iv = new ImageView(act);
            iv.setAdjustViewBounds(true);
            iv.setMaxHeight(Ui.dp(300));
            iv.setMaxWidth(Ui.dp(280));
            iv.setScaleType(ImageView.ScaleType.FIT_START);
            Bitmap b = hub.bitmap(a.thumbHash, 600);
            if (b != null) {
                iv.setImageBitmap(b);
                iv.setBackground(null);
            } else {
                iv.setMinimumHeight(Ui.dp(120));
                iv.setMinimumWidth(Ui.dp(180));
                iv.setBackground(Ui.round(Ui.CARD, 8));
            }
            iv.setClipToOutline(true);
            iv.setOutlineProvider(new android.view.ViewOutlineProvider() {
                @Override
                public void getOutline(View v, android.graphics.Outline o) { o.setRoundRect(0, 0, v.getWidth(), v.getHeight(), Ui.dp(8)); }
            });
            iv.setOnClickListener(v -> act.push(new ImageScreen(act, a), true));
            LinearLayout.LayoutParams lp = Ui.lpm(Ui.WRAP, Ui.WRAP, 0, 6, 0, 2);
            iv.setLayoutParams(lp);
            return iv;
        }
        LinearLayout r = Ui.row(act);
        r.setPadding(Ui.dp(12), Ui.dp(10), Ui.dp(12), Ui.dp(10));
        r.setBackground(Ui.round(Ui.CARD, 8));
        r.addView(Ui.text(act, "📄", 22, Ui.TEXT), Ui.lpm(Ui.WRAP, Ui.WRAP, 0, 0, 10, 0));
        LinearLayout t = Ui.col(act);
        TextView fn = Ui.text(act, a.filename, 14, Ui.BLUE);
        fn.setSingleLine(true);
        t.addView(fn);
        TextView sz = Ui.text(act, Fmt.size(a.size) + " · toque para abrir", 12, Ui.FAINT);
        t.addView(sz);
        r.addView(t, Ui.weight(1));
        ProgressBar pb = new ProgressBar(act);
        pb.setVisibility(View.GONE);
        r.addView(pb, Ui.lp(Ui.dp(24), Ui.dp(24)));
        r.setOnClickListener(v -> {
            pb.setVisibility(View.VISIBLE);
            Transfers.download(hub, a.fileId, a.filename, (f, err) -> {
                pb.setVisibility(View.GONE);
                if (err != null) act.toast(err);
                else FilesProvider.open(act, f, a.mime);
            });
        });
        LinearLayout.LayoutParams lp = Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 6, 24, 2);
        r.setLayoutParams(lp);
        return r;
    }

    private View reactionsView(Model.Message m) {
        HorizontalScrollView hs = new HorizontalScrollView(act);
        hs.setHorizontalScrollBarEnabled(false);
        LinearLayout r = Ui.row(act);
        GabcordClient c = hub.client;
        long myAcc = c != null ? c.selfAccountId() : 0, myPeer = c != null ? c.selfPeerId() : 0;
        for (Model.Reaction re : m.reactions) {
            if (re.actors.isEmpty() || re.emoji.startsWith("poll:")) continue;
            boolean mineR = re.actors.contains(myAcc) || re.actors.contains(myPeer);
            TextView chip = Ui.text(act, Fmt.reactionGlyph(re.emoji) + "  " + re.actors.size(), 13, mineR ? Ui.TEXT : Ui.MUTED);
            chip.setPadding(Ui.dp(10), Ui.dp(4), Ui.dp(10), Ui.dp(4));
            chip.setBackground(mineR ? Ui.roundStroke(0x335865F2, 12, 0xFF5865F2, 1) : Ui.round(Ui.CARD, 12));
            chip.setOnClickListener(v -> { if (c != null) c.toggleReaction(guildId, channelId, m.id, re.emoji); });
            r.addView(chip, Ui.lpm(Ui.WRAP, Ui.WRAP, 0, 0, 6, 0));
        }
        TextView add = Ui.text(act, "☺+", 13, Ui.FAINT);
        add.setPadding(Ui.dp(10), Ui.dp(4), Ui.dp(10), Ui.dp(4));
        add.setBackground(Ui.round(Ui.CARD, 12));
        add.setOnClickListener(v -> reactMenu(m));
        r.addView(add);
        hs.addView(r);
        hs.setLayoutParams(Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 6, 0, 2));
        return hs;
    }

    private View pollView(Model.Message m) {
        String[] parts = m.content.substring("/enquete ".length()).split("\\|");
        LinearLayout box = Ui.col(act);
        box.setBackground(Ui.round(Ui.CARD, 10));
        box.setPadding(Ui.dp(14), Ui.dp(12), Ui.dp(14), Ui.dp(12));
        box.addView(Ui.bold(act, "📊 " + parts[0].trim(), 15, Ui.TEXT));
        GabcordClient c = hub.client;
        long myAcc = c != null ? c.selfAccountId() : 0, myPeer = c != null ? c.selfPeerId() : 0;
        int total = 0;
        int[] votes = new int[parts.length];
        boolean[] mineV = new boolean[parts.length];
        for (Model.Reaction re : m.reactions) {
            if (!re.emoji.startsWith("poll:")) continue;
            try {
                int o = Integer.parseInt(re.emoji.substring(5)) + 1;
                if (o >= 1 && o < parts.length) {
                    votes[o] = re.actors.size();
                    total += votes[o];
                    mineV[o] = re.actors.contains(myAcc) || re.actors.contains(myPeer);
                }
            } catch (NumberFormatException ignored) {}
        }
        for (int i = 1; i < parts.length; i++) {
            final int opt = i - 1;
            String o = parts[i].trim();
            if (o.isEmpty()) continue;
            int pct = total == 0 ? 0 : votes[i] * 100 / total;
            FrameLayout row = new FrameLayout(act);
            row.setBackground(mineV[i] ? Ui.roundStroke(Ui.CARD2, 8, 0xFF5865F2, 1) : Ui.round(Ui.CARD2, 8));
            View fill = new View(act);
            fill.setBackground(Ui.round(0x405865F2, 8));
            row.addView(fill, new FrameLayout.LayoutParams(0, Ui.MATCH));
            final int fp = pct;
            row.post(() -> {
                fill.getLayoutParams().width = row.getWidth() * fp / 100;
                fill.requestLayout();
            });
            TextView t = Ui.text(act, (mineV[i] ? "✓ " : "") + o + "   " + votes[i] + " (" + pct + "%)", 14, Ui.TEXT);
            t.setPadding(Ui.dp(12), Ui.dp(9), Ui.dp(12), Ui.dp(9));
            row.addView(t);
            row.setOnClickListener(v -> { if (c != null) c.votePoll(guildId, channelId, m.id, opt); });
            box.addView(row, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 8, 0, 0));
        }
        box.addView(Ui.text(act, total + (total == 1 ? " voto" : " votos") + " · toque para votar", 12, Ui.FAINT), Ui.lpm(Ui.WRAP, Ui.WRAP, 0, 8, 0, 0));
        box.setLayoutParams(Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 6, 12, 2));
        box.setOnLongClickListener(v -> {
            messageMenu(m);
            return true;
        });
        return box;
    }
}
