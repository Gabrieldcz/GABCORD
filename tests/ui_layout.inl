// Verificação de layout: desenha cada cena em vários zooms e na menor janela e procura, sem olho humano, botão ou texto
// cortado pela borda, botões um em cima do outro e texto em cima de texto. Incluído por ui_vitrine.cpp.

namespace velox {

namespace {

struct LetraVista {
    ImRect area;
    int lista = 0;  // lista de desenho (janela) e ordem dentro dela
    int cmd = 0;
    ImVec4 recorte;
    float uv_x = 0, uv_y = 0;
};

// Todas as letras do quadro: são os retângulos com a textura da fonte e coordenadas diferentes em x e y
void LetrasDoQuadro(std::vector<LetraVista>& out, std::vector<std::string>& nomes) {
    out.clear();
    nomes.clear();
    const ImDrawData* dd = ImGui::GetDrawData();
    const ImTextureID fonte = ImGui::GetIO().Fonts->TexID;
    for (int l = 0; l < dd->CmdListsCount; ++l) {
        const ImDrawList* dl = dd->CmdLists[l];
        nomes.push_back(dl->_OwnerName ? dl->_OwnerName : "?");
        for (int k = 0; k < dl->CmdBuffer.Size; ++k) {
            const ImDrawCmd& c = dl->CmdBuffer[k];
            if (c.UserCallback || c.GetTexID() != fonte) continue;
            const ImDrawIdx* idx = dl->IdxBuffer.Data + c.IdxOffset;
            const ImDrawVert* vtx = dl->VtxBuffer.Data + c.VtxOffset;
            for (unsigned i = 0; i + 6 <= c.ElemCount;) {
                const unsigned b = idx[i];
                const bool quad = idx[i + 1] == b + 1 && idx[i + 2] == b + 2 && idx[i + 3] == b && idx[i + 4] == b + 2 && idx[i + 5] == b + 3;
                if (!quad) { i += 3; continue; }
                const ImDrawVert& p = vtx[b];
                const ImDrawVert& q = vtx[b + 2];
                i += 6;
                if (std::fabs(p.uv.x - q.uv.x) < 1e-6f || std::fabs(p.uv.y - q.uv.y) < 1e-6f) continue;
                if (vtx[b + 1].pos.y != p.pos.y || vtx[b + 3].pos.x != p.pos.x) continue;
                if ((p.col >> IM_COL32_A_SHIFT) < 40) continue;
                out.push_back({ImRect(p.pos, q.pos), l, k, c.ClipRect, p.uv.x, p.uv.y});
            }
        }
    }
}

} // namespace

// Todo nome e texto no tamanho máximo que o servidor aceita, com letras largas
void UiVitrine::Estica() {
    const std::string nome = "WWWWW Maximiliana WWWWWWWW de MM"; // 32
    const std::string cargo(32, 'W');
    const std::string canal = "canal-com-nome-no-tamanho-maximo-WWW"; // 36
    const std::string frase = "status no tamanho maximo WWWWWWWW WWWWWWW mmmmmmmm para caber ab"; // 64
    core.server_name_ = "Servidor WWWWWWWWWW com nome bem comprid"; // 40
    core.config_.username = nome;
    core.config_.custom_status = frase;
    core.self_account_.display_name = nome;
    core.self_account_.handle = "apelido_comprido_wwwwwww";
    for (auto& p : core.peers_) {
        if (IsBotPeerId(p.id)) {
            p.np_title = frase + frase;
            p.np_by = nome;
            p.np_queue = 100;
            p.np_volume = 200;
            continue;
        }
        p.username = nome;
        p.handle = "apelido_comprido_wwwwwww";
        p.custom_status = frase;
        p.bio = frase + " " + frase + " " + std::string(60, 'W');
        if (p.id % 2) p.activity = "Jogando " + frase;
        p.ping_ms = 9999;
    }
    for (auto& g : core.guilds_) {
        g.name = core.server_name_;
        for (auto& c : g.channels) {
            c.name = canal;
            if (!c.topic.empty()) c.topic = frase + " " + frase;
        }
        for (auto& r : g.roles) if (r.name != "@everyone") r.name = cargo;
        for (auto& m : g.members) m.username = nome;
        for (auto& b : g.bans) { b.display_name = nome; b.handle = "apelido_comprido_wwwwwww"; b.reason = frase + " " + frase; }
    }
    for (auto& f : core.friends_) { f.display_name = nome; f.handle = "apelido_comprido_wwwwwww"; }
    for (auto& f : core.friend_requests_) { f.display_name = nome; f.handle = "apelido_comprido_wwwwwww"; }
    for (auto& [id, ms] : core.messages_) {
        for (auto& m : ms) {
            m.author_name = nome;
            if (!m.reply_author.empty()) { m.reply_author = nome; m.reply_preview = frase + " " + frase; }
            for (auto& at : m.attachments) at.filename = std::string(90, 'W') + ".zip";
        }
    }
    core.BumpStateVersion();
}

// Cada problema vira uma linha "o quê | onde"
void UiVitrine::ConfereLayout(Alvo& a, const Cena& cena, float escala, std::vector<std::string>& achados, const std::string& cliques) {
    Sessao s(a, cena, escala, std::strncmp(cena.nome, "login", 5) != 0);
    s.Quadros(cliques.empty() ? 25 : 8);
    for (size_t i = 0; i < cliques.size();) {
        const size_t fim = std::min(cliques.find('|', i), cliques.size());
        std::string botao = cliques.substr(i, fim - i);
        i = fim + 1;
        const bool direito = botao.rfind("dir:", 0) == 0;
        if (direito) botao.erase(0, 4);
        // "Nome/Outro nome": em janela estreita alguns botões têm nome curto
        std::string curto;
        if (const size_t b = botao.find('/'); b != std::string::npos) { curto = botao.substr(b + 1); botao.resize(b); }
        auto clica = [&]() { return s.Clica(botao, "", direito ? 1 : 0) || (!curto.empty() && s.Clica(curto, "", direito ? 1 : 0)); };
        bool ok = clica();
        for (int passo = 0; !ok && passo < 12; ++passo) { // está mais para baixo numa lista
            for (ImGuiWindow* w : s.ig->Windows) {
                if (w->WasActive && w->ScrollMax.y > 0.0f && !std::strstr(w->Name, "ChatFeed")) ImGui::SetScrollY(w, std::min(w->ScrollMax.y, w->Scroll.y + w->InnerRect.GetHeight() * 0.6f));
            }
            s.Quadros(3);
            ok = clica();
        }
        // Na menor janela a lista de membros e o cartão de arquivo podem não estar na tela; no tamanho normal, sim
        if (!ok && cena.w > 900.0f) achados.push_back("não achei para clicar | " + botao);
        s.Quadros(8);
    }
    std::set<std::string> ja_anotado;
    ConfereQuadro(s, a, escala, achados, ja_anotado);
    // O que fica para baixo nas listas e nas configurações: rola cada uma até o fim, uma página por vez
    for (int passo = 0; passo < 12; ++passo) {
        bool rolou = false;
        for (ImGuiWindow* w : s.ig->Windows) {
            if (!w->WasActive || w->Scroll.y >= w->ScrollMax.y - 1.0f || std::strstr(w->Name, "ChatFeed")) continue;
            ImGui::SetScrollY(w, std::min(w->ScrollMax.y, w->Scroll.y + w->InnerRect.GetHeight() * 0.8f));
            rolou = true;
        }
        if (!rolou) break;
        s.Quadros(3);
        ConfereQuadro(s, a, escala, achados, ja_anotado);
    }
}

void UiVitrine::ConfereQuadro(Sessao& s, Alvo& a, float escala, std::vector<std::string>& achados, std::set<std::string>& ja_anotado) {
    const float tol = 1.5f * escala;
    auto anota = [&](const char* tipo, const std::string& nome, const ImRect& r) {
        char b[400];
        std::snprintf(b, sizeof(b), "%s | %s | (%.0f,%.0f)-(%.0f,%.0f)", tipo, nome.c_str(), r.Min.x / escala, r.Min.y / escala,
                      r.Max.x / escala, r.Max.y / escala);
        if (ja_anotado.insert(std::string(tipo) + nome).second) achados.push_back(b);
    };

    // Botões e campos
    const ImRect tela(0, 0, static_cast<float>(a.w), static_cast<float>(a.h));
    std::vector<const ItemVisto*> itens;
    for (const ItemVisto& it : g_itens) {
        if (it.nome.empty() || it.janela.rfind("Debug##", 0) == 0) continue;
        if (it.nome == it.janela || it.win->ChildId == it.id) continue; // a própria janela
        bool rola = false; // dá para trazer para a tela rolando esta janela ou a de fora
        for (const ImGuiWindow* w = it.win; w; w = (w->Flags & ImGuiWindowFlags_ChildWindow) ? w->ParentWindow : nullptr) {
            if (w->ScrollMax.y > 0.0f && !(w->Flags & ImGuiWindowFlags_NoScrollWithMouse)) rola = true;
        }
        if (!it.NaTela()) {
            if (!rola) anota("botão fora da janela", it.nome + " em " + it.janela, it.area);
            continue;
        }
        itens.push_back(&it);
        ImRect rec = it.recorte;
        rec.ClipWith(tela);
        if (it.area.Contains(rec)) continue; // cartão que ocupa a janela inteira dele
        // Nome do botão mais largo que ele: o ImGui corta as pontas
        if (it.largura_do_nome > it.area.GetWidth() + tol) anota("nome não cabe no botão", it.nome + " em " + it.janela, it.area);
        if (it.area.Min.x < rec.Min.x - tol || it.area.Max.x > rec.Max.x + tol) anota("botão cortado do lado", it.nome + " em " + it.janela, it.area);
        if (!rola && (it.area.Min.y < rec.Min.y - tol || it.area.Max.y > rec.Max.y + tol)) anota("botão cortado em cima ou embaixo", it.nome + " em " + it.janela, it.area);
    }
    for (size_t i = 0; i < itens.size(); ++i) {
        for (size_t j = i + 1; j < itens.size(); ++j) {
            const ItemVisto &x = *itens[i], &y = *itens[j];
            if (x.win != y.win || x.id == y.id) continue;
            if (x.opcoes & ImGuiItemFlags_AllowOverlap) continue; // feito para ficar por baixo: o clique é de quem está em cima
            ImRect r = x.area;
            if (!r.Overlaps(y.area) || x.area.Contains(y.area) || y.area.Contains(x.area)) continue;
            r.ClipWith(y.area);
            if (r.GetWidth() > tol && r.GetHeight() > tol) anota("botões sobrepostos", x.nome + " e " + y.nome + " em " + x.janela, r);
        }
    }

    // Letras
    std::vector<LetraVista> letras;
    std::vector<std::string> nomes;
    LetrasDoQuadro(letras, nomes);
    if (letras.size() < 20) anota("cena quase sem texto", "", tela);
    std::set<std::string> ja;
    for (size_t i = 0; i < letras.size(); ++i) {
        const LetraVista& x = letras[i];
        const bool na_altura = x.area.Max.y > x.recorte.y && x.area.Min.y < x.recorte.w;
        if (na_altura && ((x.area.Min.x < x.recorte.z - 1.0f && x.area.Max.x > x.recorte.z + 1.0f) ||
                          (x.area.Min.x < x.recorte.x - 1.0f && x.area.Max.x > x.recorte.x + 1.0f))) {
            anota("texto cortado", nomes[static_cast<size_t>(x.lista)], x.area);
        }
        ImRect vx = x.area;
        vx.ClipWith(ImRect(x.recorte));
        if (vx.GetWidth() < 2.0f || vx.GetHeight() < 3.0f) continue;
        for (size_t j = i + 3; j < letras.size() && letras[j].lista == x.lista; ++j) {
            const LetraVista& y = letras[j];
            ImRect r = vx;
            if (!r.Overlaps(y.area)) continue;
            r.ClipWith(y.area);
            r.ClipWith(ImRect(y.recorte));
            if (r.GetWidth() <= 0.0f || r.GetHeight() <= 0.0f) continue;
            const float menor = std::min(x.area.GetArea(), y.area.GetArea());
            if (r.GetArea() < menor * 0.35f) continue;
            if (x.uv_x == y.uv_x && x.uv_y == y.uv_y) continue; // a mesma letra desenhada duas vezes (sombra, negrito)
            char k[64];
            std::snprintf(k, sizeof(k), "%d %.0f", x.lista, x.area.Min.y / 12.0f);
            if (ja.insert(k).second) anota("texto em cima de texto", nomes[static_cast<size_t>(x.lista)], r);
        }
    }
}

} // namespace velox
