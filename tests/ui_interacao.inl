// Testes que usam a interface como uma pessoa: passam o mouse, clicam, digitam e apertam teclas por eventos do ImGui,
// sem abrir o app. Incluído no fim de ui_vitrine.cpp (usa as cenas e o estado inventado de lá).
//
// O ImGui do gabcord_tests é compilado com os ganchos de teste e avisa cada item desenhado; daí sai a lista de
// botões e campos com nome, posição e janela. O que a interface manda para o servidor cai num soquete local.

#include "client/ui_icons.hpp"
#include "common/net_socket.hpp"
#include "area_separada.hpp"

#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <cstdarg>
#include <set>

namespace {

struct ItemVisto {
    ImGuiID id = 0;
    std::string nome;   // rótulo ou id do botão ("Entrar", "##dock_mute")
    std::string janela; // nome da janela do ImGui em que ele está
    ImRect area;        // onde está desenhado
    ImRect recorte;     // pedaço da janela que aparece
    ImGuiWindow* win = nullptr;
    int opcoes = 0;     // ImGuiItemFlags
    int estado = 0;     // ImGuiItemStatusFlags
    float largura_do_nome = 0.0f; // na fonte em que foi desenhado
    bool Ativo() const { return (opcoes & ImGuiItemFlags_Disabled) == 0; }
    bool NaTela() const {
        ImRect r = area;
        r.ClipWith(recorte);
        return r.GetWidth() > 1.0f && r.GetHeight() > 1.0f;
    }
};

HWINSTA g_area_do_teste = nullptr; // a área de transferência separada (nula = o Windows não deixou)
std::vector<ItemVisto> g_itens; // os do quadro atual
std::set<std::string> g_erros_imgui; // uso errado do ImGui que ele mesmo denuncia (opção inválida, Begin sem End...)
int g_falhas_ui = 0;

#define UCHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "  [FAIL] %s (ui_interacao.inl:%d)\n", msg, __LINE__); \
        ++g_falhas_ui; \
    } else { \
        std::printf("  [PASS] %s\n", msg); \
    } \
} while (0)

} // namespace

void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* dados) {
    ImGuiWindow* w = ctx->CurrentWindow;
    if (!w) return;
    ItemVisto it;
    it.id = id;
    it.janela = w->Name;
    it.area = bb;
    it.recorte = w->ClipRect;
    it.win = w;
    it.opcoes = dados ? dados->ItemFlags : ctx->CurrentItemFlags;
    g_itens.push_back(std::move(it));
}
void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    for (size_t i = g_itens.size(); i-- > 0;) {
        if (g_itens[i].id != id) continue;
        if (g_itens[i].nome.empty() && label) {
            g_itens[i].nome = label;
            g_itens[i].largura_do_nome = ImGui::CalcTextSize(label, nullptr, true).x;
        }
        g_itens[i].estado = flags;
        return;
    }
}
void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }

namespace velox {

// Uma cena aberta por vários quadros, com mouse, teclado e o "servidor" que recebe as mensagens
struct UiVitrine::Sessao {
    Alvo& a;
    Cena c;
    float escala;
    ImGuiContext* ig = nullptr;
    std::unique_ptr<UiVitrine> v;
    int n = 0;
    std::string area_transferencia;
    TcpSocket servidor;
    std::vector<nlohmann::json> recebidas;

    Sessao(Alvo& alvo, const Cena& cena, float esc = 1.0f, bool conectado = true) : a(alvo), c(cena), escala(esc) {
        s_escala = esc;
        a.Tamanho(static_cast<UINT>(std::lround(c.w * esc)), static_cast<UINT>(std::lround(c.h * esc)));
        ig = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.DisplaySize = ImVec2(static_cast<float>(a.w), static_cast<float>(a.h));
        io.IniFilename = nullptr;
        ImGui_ImplDX11_Init(a.dev, a.ctx);
        // Copiar e colar ficam num texto do teste, nunca na área de transferência de quem usa o PC
        ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
        pio.Platform_ClipboardUserData = &area_transferencia;
        pio.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* t) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) = t ? t : "";
        };
        pio.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* {
            return static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData)->c_str();
        };
        v = std::make_unique<UiVitrine>();
        if (c.monta) c.monta(*v);
        v->ui.Init(nullptr, a.dev, a.ctx, &v->core);
        v->AparelhosInventados();
        v->ui.ApplyThemeAndFonts(esc);
        ImGui_ImplDX11_CreateDeviceObjects();
        if (conectado) Conecta();
        io.AddMousePosEvent(-1000.0f, -1000.0f);
        ig->TestEngineHookItems = true;
        ig->ErrorCallback = [](ImGuiContext* ctx, void*, const char* msg) {
            if (g_erros_imgui.insert((ctx->CurrentWindow ? ctx->CurrentWindow->Name : "") + std::string(": ") + msg).second) {
                std::fprintf(stderr, "  erro do ImGui em %s: %s\n", ctx->CurrentWindow ? ctx->CurrentWindow->Name : "?", msg);
            }
        };
        ig->IO.ConfigErrorRecoveryEnableAssert = false;
        Quadros(10);
        Recebe();
        recebidas.clear();
    }
    ~Sessao() {
        v->ui.Shutdown();
        v->core.control_out_.Stop();
        v.reset();
        ImGui_ImplDX11_Shutdown();
        ImGui::DestroyContext(ig);
        g_itens.clear();
    }
    Sessao(const Sessao&) = delete;
    Sessao& operator=(const Sessao&) = delete;

    AppUI& Ui() { return v->ui; }
    ClientCore& Core() { return v->core; }

    // ---- Servidor de mentira ----
    void Conecta() {
        TcpSocket porta;
        if (!porta.Listen(0, "127.0.0.1")) return;
        v->core.tcp_.Connect("127.0.0.1", porta.BoundPort(), 2000);
        porta.Accept(servidor, nullptr, 2000);
        v->core.control_out_.Start([core = &v->core](const nlohmann::json& j) { return core->tcp_.SendJsonFrame(j); }, nullptr);
    }
    void Recebe() {
        if (!servidor.IsValid()) return;
        v->core.control_out_.Drain(1000); // os avisos ao servidor saem por uma thread própria
        nlohmann::json j;
        while (servidor.RecvJsonFrame(j, 25) == 1) recebidas.push_back(j);
    }
    // Última mensagem desse tipo que a interface mandou desde o último Esquece()
    const nlohmann::json* Mandou(const std::string& tipo) {
        Recebe();
        for (size_t i = recebidas.size(); i-- > 0;) {
            if (recebidas[i].value("type", std::string{}) == tipo) return &recebidas[i];
        }
        return nullptr;
    }
    void Esquece() {
        Recebe();
        recebidas.clear();
    }

    // ---- Quadros ----
    void Quadros(int k = 1) {
        for (int i = 0; i < k; ++i) {
            g_itens.clear();
            Quadro(a, *v, c, n++, 1.0f / 30.0f, nullptr, nullptr);
        }
    }

    // ---- Achar ----
    // O último item visível com esse nome (o que está mais por cima). `janela` filtra por um pedaço do nome da janela.
    const ItemVisto* Acha(const std::string& nome, const std::string& janela = "") const {
        for (size_t i = g_itens.size(); i-- > 0;) {
            const ItemVisto& it = g_itens[i];
            if (!it.NaTela()) continue;
            // As listas (BeginCombo) não dizem o nome: confere pelo id
            if (it.nome != nome && !(it.nome.empty() && it.win && it.id == it.win->GetID(nome.c_str()))) continue;
            if (!janela.empty() && it.janela.find(janela) == std::string::npos) continue;
            return &it;
        }
        return nullptr;
    }
    static bool PopupAberto() {
        return ImGui::GetCurrentContext()->OpenPopupStack.Size > 0;
    }
    static std::string PopupDeCima() {
        const auto& p = ImGui::GetCurrentContext()->OpenPopupStack;
        return p.Size > 0 && p.back().Window ? p.back().Window->Name : std::string{};
    }

    // ---- Mouse (posições de tela, já na escala) ----
    void VaiPara(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        Quadros(2);
    }
    void ClicaEm(ImVec2 p, int botao = 0) {
        VaiPara(p);
        ImGui::GetIO().AddMouseButtonEvent(botao, true);
        Quadros(2);
        ImGui::GetIO().AddMouseButtonEvent(botao, false);
        Quadros(3);
    }
    static ImVec2 Centro(const ItemVisto& it) {
        ImRect r = it.area;
        r.ClipWith(it.recorte);
        return r.GetCenter();
    }
    bool PassaMouse(const std::string& nome, const std::string& janela = "") {
        const ItemVisto* it = Acha(nome, janela);
        if (!it) return false;
        VaiPara(Centro(*it));
        return true;
    }
    bool Clica(const std::string& nome, const std::string& janela = "", int botao = 0) {
        const ItemVisto* it = Acha(nome, janela);
        if (!it) return false;
        ClicaEm(Centro(*it), botao);
        return true;
    }

    // Passa o mouse nesse ponto e devolve a dica que apareceu (vazio = nenhuma)
    std::string Dica(ImVec2 p) {
        VaiPara(ImVec2(-1000.0f, -1000.0f));
        icons::GetTooltipState().title.clear();
        VaiPara(p);
        Quadros(2);
        if (!icons::GetTooltipState().title.empty()) return icons::GetTooltipState().title;
        for (const ImGuiWindow* w : ig->Windows) {
            if (w->WasActive && (w->Flags & ImGuiWindowFlags_Tooltip)) return "(dica do ImGui)";
        }
        return {};
    }

    // Clica no X da barra de título da janela que está por cima
    bool ClicaNoX() {
        const auto& p = ig->OpenPopupStack;
        if (p.Size == 0 || !p.back().Window) return false;
        const ImGuiID id = p.back().Window->GetID("#CLOSE");
        for (const ItemVisto& it : g_itens) {
            if (it.id != id) continue;
            ClicaEm(it.area.GetCenter());
            return true;
        }
        return false;
    }

    // ---- Teclado, na mesma ordem em que o Windows manda (modificador, tecla, letra, soltar) ----
    void Modificador(ImGuiKey mod, bool baixo) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(mod, baixo);
        io.AddKeyEvent(mod == ImGuiMod_Shift ? ImGuiKey_LeftShift : mod == ImGuiMod_Ctrl ? ImGuiKey_LeftCtrl : ImGuiKey_LeftAlt, baixo);
    }
    void Tecla(ImGuiKey k, int mods = 0) {
        ImGuiIO& io = ImGui::GetIO();
        for (ImGuiKey m : {ImGuiMod_Ctrl, ImGuiMod_Shift, ImGuiMod_Alt}) if (mods & m) Modificador(m, true);
        if (mods) Quadros(1);
        io.AddKeyEvent(k, true);
        Quadros(2);
        io.AddKeyEvent(k, false);
        Quadros(1);
        for (ImGuiKey m : {ImGuiMod_Alt, ImGuiMod_Shift, ImGuiMod_Ctrl}) if (mods & m) Modificador(m, false);
        Quadros(2);
    }
    // Uma letra com a tecla e o Shift que o teclado brasileiro usa para ela
    void Letra(unsigned c) {
        ImGuiIO& io = ImGui::GetIO();
        ImGuiKey k = ImGuiKey_None;
        bool shift = false;
        if (c >= 'a' && c <= 'z') k = static_cast<ImGuiKey>(ImGuiKey_A + (c - 'a'));
        else if (c >= 'A' && c <= 'Z') { k = static_cast<ImGuiKey>(ImGuiKey_A + (c - 'A')); shift = true; }
        else if (c >= '0' && c <= '9') k = static_cast<ImGuiKey>(ImGuiKey_0 + (c - '0'));
        else if (c == ' ') k = ImGuiKey_Space;
        else if (c == '@') { k = ImGuiKey_2; shift = true; }
        else if (c == '!') { k = ImGuiKey_1; shift = true; }
        else if (c == '#') { k = ImGuiKey_3; shift = true; }
        else if (c == '*') { k = ImGuiKey_8; shift = true; }
        else if (c == '(') { k = ImGuiKey_9; shift = true; }
        else if (c == ')') { k = ImGuiKey_0; shift = true; }
        else if (c == '_') { k = ImGuiKey_Minus; shift = true; }
        else if (c == '-') k = ImGuiKey_Minus;
        else if (c == '?') { k = ImGuiKey_Slash; shift = true; }
        else if (c == '/') k = ImGuiKey_Slash;
        else if (c == '.') k = ImGuiKey_Period;
        else if (c == ',') k = ImGuiKey_Comma;
        else if (c == ':') { k = ImGuiKey_Semicolon; shift = true; }
        if (shift) Modificador(ImGuiMod_Shift, true);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, true);
        io.AddInputCharacter(c);
        Quadros(2);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, false);
        if (shift) Modificador(ImGuiMod_Shift, false);
        Quadros(1);
    }
    void Digita(const char* utf8) {
        const char* fim = utf8 + std::strlen(utf8);
        while (utf8 < fim) {
            unsigned c = 0;
            utf8 += ImTextCharFromUtf8(&c, utf8, fim);
            Letra(c);
        }
    }
};

int UiVitrine::ListaItens(Alvo& a, const Cena& c, float escala) {
    Sessao s(a, c, escala);
    s.Quadros(30);
    for (const ItemVisto& it : g_itens) {
        std::printf("%s%s %-34s (%4.0f,%4.0f)-(%4.0f,%4.0f)  %s\n", it.NaTela() ? " " : "-", it.Ativo() ? " " : "x", it.nome.c_str(),
                    it.area.Min.x / escala, it.area.Min.y / escala, it.area.Max.x / escala, it.area.Max.y / escala, it.janela.c_str());
    }
    return 0;
}

int UiVitrine::TestaInteracao(Alvo& a) {
    const auto logado = [](UiVitrine& v) { v.MontaLogado(); };
    const auto em_call = [](UiVitrine& v) {
        v.MontaLogado();
        v.EntraNaCall(true);
    };

    // O erro que chegou ao usuário na 1.8.0: Shift + letra não escrevia nada no chat
    {
        Sessao s(a, Cena{"chat", logado, nullptr});
        UCHECK(s.Clica("##msg_input"), "Chat: o campo de mensagem recebe o clique");
        s.Digita("Oi BIA!");
        UCHECK(std::string(s.Ui().buf_chat_input_) == "Oi BIA!", "Chat: maiúsculas e ! com Shift saem no campo");
        s.Tecla(ImGuiKey_Enter, ImGuiMod_Shift);
        s.Digita("Tudo certo?");
        UCHECK(std::string(s.Ui().buf_chat_input_) == "Oi BIA!\nTudo certo?", "Chat: Shift+Enter quebra a linha sem enviar, e ? sai com Shift");
        UCHECK(!s.Mandou("send_message"), "Chat: nada foi enviado antes do Enter");
        s.Tecla(ImGuiKey_Enter);
        const nlohmann::json* m = s.Mandou("send_message");
        UCHECK(m && m->value("content", std::string{}) == "Oi BIA!\nTudo certo?", "Chat: Enter envia a mensagem com as duas linhas");
        UCHECK(s.Ui().buf_chat_input_[0] == '\0', "Chat: o campo fica vazio depois de enviar");
        s.Digita("a@b_c");
        UCHECK(std::string(s.Ui().buf_chat_input_) == "a@b_c", "Chat: continua digitando sem clicar de novo, com @ e _");
    }

    // Ctrl+C na conversa, com a cópia de verdade do app, numa área de transferência só do teste
    if (GetProcessWindowStation() == g_area_do_teste) {
        Sessao s(a, Cena{"chat", logado, nullptr});
        ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* t) { CopyTextToClipboard(nullptr, t ? t : ""); };
        const auto marca = [&](ImVec2 de, ImVec2 ate) {
            s.VaiPara(de);
            ImGui::GetIO().AddMouseButtonEvent(0, true);
            s.Quadros(2);
            s.VaiPara(ate);
            ImGui::GetIO().AddMouseButtonEvent(0, false);
            s.Quadros(3);
        };
        CopyTextToClipboard(nullptr, "antes");
        s.Tecla(ImGuiKey_C, ImGuiMod_Ctrl);
        UCHECK(ClipboardText() == "antes", "Chat: Ctrl+C sem nada marcado não mexe no que já estava copiado");
        // Logo abaixo do nome da última mensagem com texto na tela
        for (size_t i = g_itens.size(); i-- > 0 && s.Ui().text_sel_.empty();) {
            const ItemVisto it = g_itens[i];
            if (it.nome != "##chat_name" || !it.NaTela()) continue;
            marca(ImVec2(it.area.Min.x + 1.0f, it.area.Max.y + 12.0f), ImVec2(it.area.Min.x + 400.0f, it.area.Max.y + 12.0f));
        }
        const std::string marcado = s.Ui().text_sel_;
        s.Tecla(ImGuiKey_C, ImGuiMod_Ctrl);
        UCHECK(marcado.size() > 3 && ClipboardText() == marcado, "Chat: Ctrl+C copia o trecho marcado na conversa");

        // Cursor no campo, com texto marcado lá: o Ctrl+C é do campo
        s.Clica("##msg_input");
        s.Digita("rascunho");
        s.Tecla(ImGuiKey_A, ImGuiMod_Ctrl);
        s.Tecla(ImGuiKey_C, ImGuiMod_Ctrl);
        UCHECK(ClipboardText() == "rascunho", "Chat: com texto marcado no campo, Ctrl+C copia o do campo");
    } else {
        std::printf("  (Ctrl+C na conversa: o Windows não deixou abrir uma área separada; teste pulado)\n");
    }

    // Na menor janela o nome comprido passa por baixo da barra de "Reagir/Responder"
    {
        Cena pequena{"chat", [](UiVitrine& v) { v.MontaLogado(); v.Estica(); }, nullptr};
        pequena.w = 840;
        pequena.h = 560;
        Sessao s(a, pequena);
        bool em_cima_do_nome = false;
        for (const ItemVisto& it : std::vector<ItemVisto>(g_itens)) {
            if (it.nome != "##chat_name" || !it.NaTela()) continue;
            s.VaiPara(ImVec2(it.area.Min.x + 20.0f, it.area.Max.y + 6.0f));
            const ItemVisto* reagir = s.Acha("##q_react");
            if (!reagir || !reagir->area.Overlaps(it.area)) continue;
            ImRect r = reagir->area;
            r.ClipWith(it.area);
            s.ClicaEm(r.GetCenter());
            em_cima_do_nome = true;
            break;
        }
        UCHECK(em_cima_do_nome && s.Ui().reaction_picker_msg_id_ != 0 && Sessao::PopupAberto(),
               "Chat: Reagir funciona mesmo com um nome comprido por baixo do botão");
    }

    // Editar: seta para cima abre a última mensagem, com as mesmas teclas do campo normal
    {
        Sessao s(a, Cena{"chat", logado, nullptr});
        s.Clica("##msg_input");
        s.Tecla(ImGuiKey_UpArrow);
        UCHECK(s.Ui().editing_msg_id_ != 0, "Editar: seta para cima com o campo vazio abre a última mensagem");
        s.Quadros(4);
        s.Tecla(ImGuiKey_End, ImGuiMod_Ctrl);
        s.Digita(" JÁ?");
        s.Tecla(ImGuiKey_Enter, ImGuiMod_Shift);
        s.Digita("OK");
        UCHECK(std::string(s.Ui().buf_edit_msg_) == "tô dentro, entro às 21h em ponto JÁ?\nOK", "Editar: maiúsculas, ? e Shift+Enter funcionam");
        s.Tecla(ImGuiKey_Enter);
        const nlohmann::json* m = s.Mandou("edit_message");
        UCHECK(m && m->value("content", std::string{}).find("JÁ?\nOK") != std::string::npos, "Editar: Enter salva");
        s.Quadros(3);
        s.Clica("##msg_input");
        s.Tecla(ImGuiKey_UpArrow);
        s.Quadros(3);
        s.Esquece();
        s.Digita("descartar");
        s.Tecla(ImGuiKey_Escape);
        UCHECK(s.Ui().editing_msg_id_ == 0 && !s.Mandou("edit_message"), "Editar: Esc desiste sem salvar");
    }

    // Cada janela: abre pelo botão de verdade, fecha com Esc e com o X
    {
        struct Janela { const char* botao; const char* titulo; bool call; };
        const Janela janelas[] = {
            {"##dock_cfg", "Configurações", false}, {"##hdr_roles", "Cargos e moderação", false},
            {"##hdr_inv", "Convidar amigos", false}, {"##add_tch", "Criar canal", false},
            {"##add_vch", "Criar canal", false}, {"##dock_share", "Compartilhar tela", true},
            {"##side_quick_k", "", false},
        };
        for (const Janela& j : janelas) {
            Sessao s(a, Cena{"janela", j.call ? std::function<void(UiVitrine&)>(em_call) : logado, nullptr});
            const std::string nome = j.titulo[0] ? j.titulo : "Busca rápida";
            s.Clica(j.botao);
            s.Quadros(4);
            const std::string aberta = Sessao::PopupDeCima();
            UCHECK(!aberta.empty() && aberta.find(j.titulo) != std::string::npos, (nome + ": abre pelo botão " + j.botao).c_str());
            s.Tecla(ImGuiKey_Escape);
            s.Quadros(3);
            UCHECK(!Sessao::PopupAberto(), (nome + ": Esc fecha").c_str());
            if (!j.titulo[0]) continue;
            s.Clica(j.botao);
            s.Quadros(4);
            UCHECK(s.ClicaNoX(), (nome + ": tem o X de fechar").c_str());
            UCHECK(!Sessao::PopupAberto(), (nome + ": o X fecha").c_str());
            s.Clica(j.botao);
            s.Quadros(4);
            Sleep(260); // o clique fora só vale um instante depois de abrir
            s.ClicaEm(ImVec2(6.0f, 400.0f));
            UCHECK(!Sessao::PopupAberto(), (nome + ": clicar fora fecha").c_str());
        }
    }

    // Mudo e surdo: estado e aviso ao servidor, pelo dock, pelo palco e pelo teclado
    {
        Sessao s(a, Cena{"call", em_call, [](UiVitrine& v, int q) { if (q == 0) v.ui.viewing_voice_stage_ = true; }});
        for (const char* b : {"##dock_mic", "##vc_mic"}) {
            s.Esquece();
            s.Clica(b);
            const nlohmann::json* m = s.Mandou("voice_state");
            UCHECK(s.Core().IsMuted() && m && m->value("muted", false), (std::string("Mudo liga por ") + b).c_str());
            s.Tecla(ImGuiKey_Space);
            s.Tecla(ImGuiKey_Enter);
            UCHECK(s.Core().IsMuted(), (std::string("Espaço e Enter depois do clique não desfazem o mudo: ") + b).c_str());
            s.Clica(b);
            UCHECK(!s.Core().IsMuted(), (std::string("Mudo desliga por ") + b).c_str());
        }
        for (const char* b : {"##dock_deaf", "##vc_deaf"}) {
            s.Clica(b);
            UCHECK(s.Core().IsDeafened(), (std::string("Ensurdecer liga por ") + b).c_str());
            s.Clica(b);
            UCHECK(!s.Core().IsDeafened(), (std::string("Ensurdecer desliga por ") + b).c_str());
        }
        s.Tecla(ImGuiKey_M, ImGuiMod_Ctrl | ImGuiMod_Shift);
        UCHECK(s.Core().IsMuted(), "Ctrl+Shift+M liga o mudo na call");
        s.Tecla(ImGuiKey_M, ImGuiMod_Ctrl | ImGuiMod_Shift);
        s.Tecla(ImGuiKey_D, ImGuiMod_Ctrl | ImGuiMod_Shift);
        UCHECK(!s.Core().IsMuted() && s.Core().IsDeafened(), "Ctrl+Shift+M desliga o mudo e Ctrl+Shift+D ensurdece");
        s.Tecla(ImGuiKey_D, ImGuiMod_Ctrl | ImGuiMod_Shift);
        s.Esquece();
        s.Clica("##vc_hangup");
        UCHECK(s.Core().active_voice_channel_id_ == 0 && s.Mandou("leave_voice"), "Desligar sai da call");
    }

    // Tela cheia da transmissão
    {
        Sessao s(a, Cena{"call-tela", [](UiVitrine& v) {
            v.MontaLogado();
            v.EntraNaCall(false);
            v.AssisteTela();
        }, [](UiVitrine& v, int q) {
            if (q == 0) v.ui.viewing_voice_stage_ = true;
            if (q < 3) v.QuadroDeTela();
        }});
        s.Tecla(ImGuiKey_F);
        UCHECK(s.Ui().stream_theatre_mode_, "Tela cheia: F entra");
        s.Tecla(ImGuiKey_Escape);
        UCHECK(!s.Ui().stream_theatre_mode_ && s.Ui().viewing_voice_stage_, "Tela cheia: Esc sai e continua no palco");
        UCHECK(s.Clica("##fs_btn") && s.Ui().stream_theatre_mode_, "Tela cheia: o botão entra");
        s.Clica("##fs_btn");
        UCHECK(!s.Ui().stream_theatre_mode_, "Tela cheia: o botão sai");
        s.Clica("##svol_mute");
        UCHECK(s.Core().Config().audio.stream_output_volume < 0.01f, "Som da transmissão: o botão silencia");
        s.Clica("##svol_mute");
        UCHECK(s.Core().Config().audio.stream_output_volume > 0.1f, "Som da transmissão: o botão devolve o volume");
        s.Clica("Parar de assistir");
        UCHECK(s.Core().watching_streamer_id_.load() == 0, "Parar de assistir para mesmo");
    }

    // Perguntas "Tem certeza?": nada perigoso acontece com Enter, Espaço ou Esc
    {
        Sessao s(a, Cena{"confirmacao", logado, nullptr});
        int vezes = 0;
        auto pergunta = [&]() {
            s.Ui().RequestConfirm("Banir do servidor", "Banir Bia?", "Banir", [&vezes]() { ++vezes; });
            s.Quadros(5);
        };
        pergunta();
        s.Tecla(ImGuiKey_Enter);
        UCHECK(vezes == 0, "Tem certeza: Enter logo que abre não confirma");
        if (!Sessao::PopupAberto()) pergunta();
        s.Tecla(ImGuiKey_Space);
        UCHECK(vezes == 0, "Tem certeza: Espaço não confirma");
        if (!Sessao::PopupAberto()) pergunta();
        s.Tecla(ImGuiKey_Escape);
        UCHECK(vezes == 0 && !Sessao::PopupAberto(), "Tem certeza: Esc desiste");
        pergunta();
        s.Clica("Cancelar##cf_no");
        UCHECK(vezes == 0 && !Sessao::PopupAberto(), "Tem certeza: Cancelar desiste");
        pergunta();
        s.Clica("Banir##cf_yes");
        UCHECK(vezes == 1 && !Sessao::PopupAberto(), "Tem certeza: o clique no botão vermelho confirma uma vez");
        pergunta();
        for (int i = 0; i < 6; ++i) {
            s.Tecla(ImGuiKey_Tab);
            const ItemVisto* sim = s.Acha("Banir##cf_yes");
            if (sim && s.ig->NavId == sim->id) break;
        }
        s.Tecla(ImGuiKey_Enter);
        UCHECK(vezes == 2, "Tem certeza: Tab até o botão vermelho e Enter confirma (de propósito)");
    }

    // Soundboard: o botão abre e fecha; Esc e clique fora fecham (e continua fechado)
    {
        Sessao s(a, Cena{"soundboard", em_call, [](UiVitrine& v, int q) { if (q == 0) v.ui.viewing_voice_stage_ = true; }});
        for (int jeito = 0; jeito < 3; ++jeito) {
            static const char* const kJeito[] = {"Esc", "clicar fora", "clicar no botão de novo"};
            s.Clica("##vc_soundboard");
            s.Quadros(4);
            UCHECK(Sessao::PopupAberto(), "Soundboard: o botão abre o painel");
            if (jeito == 0) s.Tecla(ImGuiKey_Escape);
            else if (jeito == 1) s.ClicaEm(ImVec2(700.0f, 60.0f));
            else s.Clica("##vc_soundboard");
            s.Quadros(6);
            UCHECK(!Sessao::PopupAberto() && !s.Ui().sb_panel_open_, (std::string("Soundboard: fecha com ") + kJeito[jeito]).c_str());
            Sleep(20);
            s.Quadros(15);
        }
    }

    // Busca rápida: digita e entra no canal
    {
        Sessao s(a, Cena{"busca", logado, nullptr});
        s.Tecla(ImGuiKey_K, ImGuiMod_Ctrl);
        s.Quadros(4);
        UCHECK(Sessao::PopupAberto(), "Busca rápida: Ctrl+K abre");
        s.Digita("CLIPES");
        s.Tecla(ImGuiKey_Enter);
        s.Quadros(3);
        UCHECK(s.Ui().selected_text_channel_id_ == 7002 && !Sessao::PopupAberto(), "Busca rápida: digitar e Enter abre o canal");
        s.Tecla(ImGuiKey_UpArrow, ImGuiMod_Alt);
        UCHECK(s.Ui().selected_text_channel_id_ == kCanalGeral, "Alt+seta para cima volta para o canal de cima");
    }

    // Criar canal
    {
        Sessao s(a, Cena{"criar-canal", logado, nullptr});
        s.Clica("##add_vch");
        s.Quadros(4);
        s.Tecla(ImGuiKey_Enter);
        UCHECK(!s.Mandou("create_channel"), "Criar canal: Enter sem nome não cria nada");
        if (!Sessao::PopupAberto()) { s.Clica("##add_vch"); s.Quadros(4); }
        s.Digita("Sala DOIS");
        s.Tecla(ImGuiKey_Enter);
        const nlohmann::json* m = s.Mandou("create_channel");
        UCHECK(m && m->value("name", std::string{}) == "Sala DOIS", "Criar canal: já abre com o cursor no nome e Enter cria");
    }

    // Login só com o teclado
    {
        Sessao s(a, Cena{"login", [](UiVitrine&) {}, nullptr}, 1.0f, false);
        s.Digita("Voce@Exemplo.com");
        UCHECK(std::string(s.Ui().buf_auth_email_) == "Voce@Exemplo.com", "Login: já abre com o cursor no e-mail e aceita @ e maiúsculas");
        s.Tecla(ImGuiKey_Tab);
        s.Digita("Senha#1");
        UCHECK(std::string(s.Ui().buf_auth_password_) == "Senha#1", "Login: Tab leva para a senha");
    }

    // Esc fecha uma coisa de cada vez
    {
        Sessao s(a, Cena{"cargos", logado, nullptr});
        s.Clica("##hdr_roles");
        s.Quadros(4);
        s.Clica("##r_sel", "##RoleList");
        s.Ui().RequestConfirm("Excluir cargo", "Excluir?", "Excluir", []() {}, AppUI::kConfirmRoles);
        s.Quadros(5);
        UCHECK(Sessao::PopupDeCima().find("gab_confirm") != std::string::npos, "Cargos: a pergunta abre por cima");
        s.Tecla(ImGuiKey_Escape);
        UCHECK(Sessao::PopupDeCima().find("Cargos") != std::string::npos, "Cargos: Esc fecha só a pergunta");
        s.Tecla(ImGuiKey_Escape);
        UCHECK(!Sessao::PopupAberto(), "Cargos: o segundo Esc fecha a janela");
    }

    // Configurações: cada aba, lista aberta e gravação de atalho
    {
        Sessao s(a, Cena{"config", logado, nullptr});
        s.Clica("##dock_cfg");
        s.Quadros(4);
        for (int i = 0; i < 6; ++i) {
            std::vector<ImVec2> abas;
            for (const ItemVisto& it : g_itens) if (it.nome == "##cfg_nav_row") abas.push_back(Sessao::Centro(it));
            if (static_cast<int>(abas.size()) > i) s.ClicaEm(abas[static_cast<size_t>(i)]);
            UCHECK(s.Ui().settings_section_ == i, ("Configurações: abre a aba " + std::to_string(i + 1)).c_str());
        }
        s.Ui().settings_section_ = 2;
        s.Quadros(3);
        UCHECK(s.Clica("##hkkey_mute") && s.Ui().capturing_mute_key_, "Atalhos: clicar na tecla começa a gravar");
        s.Tecla(ImGuiKey_Escape);
        s.Quadros(2);
        UCHECK(Sessao::PopupAberto(), "Atalhos: Esc durante a gravação não fecha as configurações");
        s.Ui().capturing_mute_key_ = false;
        s.Ui().settings_section_ = 0;
        s.Quadros(3);
    }

    // Perfil editado e não salvo: fechar avisa uma vez, e só a segunda descarta
    {
        Sessao s(a, Cena{"perfil-editado", logado, nullptr});
        auto abre = [&]() {
            s.Ui().settings_section_ = 1;
            s.Clica("##dock_cfg");
            s.Quadros(4);
        };
        const std::string nome = s.Core().config_.username;
        abre();
        s.Clica("##nick");
        s.Tecla(ImGuiKey_End);
        s.Digita(" JR");
        s.Esquece();
        s.Clica("##sw"); // uma cor: salva só a cor
        UCHECK(s.Core().config_.username == nome, "Perfil: escolher uma cor não salva o apelido pela metade");
        UCHECK(s.Clica("###cfg_fechar") || s.Clica("Fechar###cfg_fechar"), "Perfil: o botão Fechar está lá");
        s.Quadros(3);
        UCHECK(Sessao::PopupDeCima() == "Configurações" && s.Ui().settings_section_ == 1, "Perfil: fechar sem salvar avisa e mantém a janela");
        UCHECK(std::string(s.Ui().buf_username_) == nome + " JR", "Perfil: o texto digitado continua lá");
        s.Clica("Salvar perfil");
        UCHECK(s.Core().config_.username == nome + " JR", "Perfil: Salvar perfil no rodapé salva");
        s.Tecla(ImGuiKey_Escape);
        s.Quadros(3);
        UCHECK(!Sessao::PopupAberto(), "Perfil: salvo, Esc fecha direto");
        abre();
        s.Clica("##nick");
        s.Digita("xyz");
        s.Tecla(ImGuiKey_Escape);
        UCHECK(Sessao::PopupAberto() && s.Ui().PerfilMudou(), "Perfil: digitando, Esc só sai do campo e não perde o texto");
        s.ClicaNoX();
        s.Quadros(3);
        UCHECK(Sessao::PopupAberto(), "Perfil: o X também avisa");
        s.ClicaNoX();
        s.Quadros(3);
        UCHECK(!Sessao::PopupAberto() && s.Core().config_.username == nome + " JR", "Perfil: fechar de novo descarta");
    }

    // Mudar a qualidade com a transmissão no ar (pela engrenagem do palco e pelo botão direito do painel da voz)
    {
        const std::vector<Cena> cenas = Cenas();
        Sessao s(a, *std::find_if(cenas.begin(), cenas.end(), [](const Cena& c) { return std::strcmp(c.nome, "transmitindo") == 0; }));
        UCHECK(s.Clica("##dock_share", "", 1), "Transmissão: botão direito no painel da voz");
        s.Quadros(4);
        UCHECK(Sessao::PopupDeCima() == "Compartilhar tela", "Transmissão: botão direito abre as opções sem encerrar");
        s.Tecla(ImGuiKey_Escape);
        s.Quadros(4);
        UCHECK(s.Clica("##st_qual"), "Transmissão: engrenagem no palco");
        s.Quadros(4);
        s.Clica("720p");
        UCHECK(s.Clica("Aplicar na transmissão"), "Transmissão: o botão diz que aplica, não que inicia");
        s.Quadros(4);
        UCHECK(!Sessao::PopupAberto() && s.Core().streaming_active_.load() && s.Core().stream_change_pending_.load(),
               "Transmissão: aplicar troca a qualidade e continua no ar");
    }

    // Janela mínima: acompanha a escala e nunca passa do monitor
    {
        HWND w = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 50, 50, 840, 560, nullptr, nullptr, nullptr, nullptr);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
        const LONG mw = mi.rcWork.right - mi.rcWork.left, mh = mi.rcWork.bottom - mi.rcWork.top;
        Sessao s(a, Cena{"janela", logado, nullptr});
        HWND antes = s.Ui().hwnd_;
        s.Ui().hwnd_ = w;
        s.Ui().ApplyThemeAndFonts(1.5f);
        ImGui_ImplDX11_CreateDeviceObjects();
        const SIZE m = MinWindowSize(w);
        RECT r{};
        GetWindowRect(w, &r);
        UCHECK(m.cx == std::min<LONG>(1260, mw) && m.cy == std::min<LONG>(840, mh), "Janela mínima cresce com a escala do Windows e o zoom");
        UCHECK(r.right - r.left >= m.cx && r.bottom - r.top >= m.cy && r.right <= mi.rcWork.right && r.bottom <= mi.rcWork.bottom,
               "Zoom maior numa janela pequena: a janela cresce e continua no monitor");
        s.Ui().hwnd_ = antes;
        s.Ui().ApplyThemeAndFonts(1.0f);
        ImGui_ImplDX11_CreateDeviceObjects();
        DestroyWindow(w);
    }

    // Busca na lista de amigos
    {
        const std::vector<Cena> cenas = Cenas();
        const Cena muitos = *std::find_if(cenas.begin(), cenas.end(), [](const Cena& c) { return std::strcmp(c.nome, "amigos-muitos") == 0; });
        Sessao s(a, muitos);
        auto linhas = []() {
            return std::count_if(g_itens.begin(), g_itens.end(), [](const ItemVisto& i) { return i.nome == "Remover"; });
        };
        UCHECK(linhas() > 5 && s.Clica("##fr_search"), "Amigos: lista comprida tem busca");
        s.Digita("antonia");
        s.Quadros(2);
        UCHECK(linhas() == 1, "Amigos: a busca ignora acento e maiúscula");
        s.Digita("zzz");
        s.Quadros(2);
        UCHECK(linhas() == 0 && s.Acha("##fr_search"), "Amigos: sem resultado, o campo continua lá para apagar");
    }

    // Menus do botão direito
    {
        Sessao s(a, Cena{"menus", em_call, nullptr});
        for (const char* alvo : {"##guild_icon", "##tch", "##vch", "##vp", "##dock_self_prof", "##mem_btn", "##att_info"}) {
            const bool achou = s.Clica(alvo, "", 1);
            s.Quadros(3);
            UCHECK(achou && Sessao::PopupAberto(), (std::string("Botão direito abre o menu em ") + alvo).c_str());
            int opcoes = 0;
            for (const ItemVisto& it : g_itens) {
                if (it.win && it.janela == Sessao::PopupDeCima() && it.NaTela() && !it.nome.empty() && it.nome[0] != '#') ++opcoes;
            }
            UCHECK(opcoes > 0, (std::string("O menu tem opções em ") + alvo).c_str());
            s.Tecla(ImGuiKey_Escape);
            s.Quadros(3);
            UCHECK(!Sessao::PopupAberto(), (std::string("Esc fecha o menu de ") + alvo).c_str());
        }
    }

    // Modo leve ligado pelo jogo: só enquanto a pessoa está no jogo
    {
        Sessao s(a, Cena{"leve", em_call, nullptr});
        s.Core().config_.modo_leve = false;
        s.Core().config_.modo_leve_com_jogo = true;
        s.Core().game_name_cache_empty_.store(false);
        UCHECK(s.Core().ModoLeveAtivo(false), "Modo leve: liga sozinho com o jogo na frente");
        UCHECK(!s.Core().ModoLeveAtivo(true), "Modo leve: com o GABCORD na frente tudo volta ao normal, mesmo com o jogo aberto");
        s.Quadros(2);
        UCHECK(s.Ui().modo_leve_ui_, "Modo leve: a interface sem foco fica leve");
        s.Core().config_.modo_leve = true;
        UCHECK(s.Core().ModoLeveAtivo(true), "Modo leve: ligado pela pessoa vale sempre");
    }

    // Todo botão só de ícone diz o que faz
    {
        for (const auto& c : Cenas()) {
            const std::string nome = c.nome;
            if (nome != "chat" && nome != "call" && nome != "call-tela" && nome != "amigos") continue;
            Sessao s(a, c);
            s.Quadros(10);
            const std::vector<ItemVisto> itens = g_itens;
            std::string mudos;
            for (const ItemVisto& it : itens) {
                const bool quadrado = std::fabs(it.area.GetWidth() - it.area.GetHeight()) < 2.0f && it.area.GetWidth() < 80.0f;
                if (!it.NaTela() || !it.Ativo() || !quadrado || it.nome.rfind("##", 0) != 0) continue;
                if (it.nome.find("chat_av") != std::string::npos) continue; // a foto da pessoa: o nome está do lado
                if (s.Dica(Sessao::Centro(it)).empty()) mudos += " " + it.nome;
            }
            UCHECK(mudos.empty(), ("Dica em todo botão de ícone (" + nome + "):" + mudos).c_str());
        }
    }
    // Dois aparelhos com o mesmo nome (dois headsets iguais): dá para escolher o segundo
    {
        Sessao s(a, Cena{"aparelhos", logado, nullptr});
        s.Clica("##dock_cfg");
        s.Quadros(4);
        s.Ui().cap_devices_ = {{"id-1", "Headset USB", false}, {"id-2", "Headset USB", false}};
        s.Core().config_.audio.capture_device_id.clear();
        s.Clica("##in_dev");
        s.Quadros(3);
        UCHECK(s.Clica("Headset USB") && s.Core().config_.audio.capture_device_id == "id-2", "Voz: com dois microfones de mesmo nome, o segundo também é escolhido");
    }

    return g_falhas_ui;
}

// Varreduras por todas as cenas (demoram mais)
int UiVitrine::VarreCenas(Alvo& a) {
    // Clica em tudo, em todas as cenas, menos no que mexe com o PC de verdade (arquivos, câmera, microfone, atualização)
    for (const auto& c : Cenas()) {
        if (std::strncmp(c.nome, "login", 5) == 0 || std::strcmp(c.nome, "conectando") == 0) continue;
        Sessao s(a, c);
        s.Quadros(10);
        std::set<std::string> feitos;
        for (int n = 0; n < 60; ++n) {
            const ItemVisto* alvo = nullptr;
            const std::string cima = Sessao::PopupDeCima();
            for (const ItemVisto& it : g_itens) {
                if (!it.NaTela() || !it.Ativo() || it.nome.empty() || it.nome == it.janela || feitos.count(it.nome)) continue;
                if (!cima.empty() && it.janela.rfind(cima, 0) != 0) continue;
                bool perigoso = false;
                for (const char* x : {"att_dl", "att_info", "attach_file", "rec_voice", "_cam", "cam_", "Alterar", "Testar", "Procurar", "Iniciar",
                                      "Criar / at", "Atualizar agora", "Adicionar som", "official", "Windows", "Debug##", "GabcordRoot"}) {
                    if (it.nome.find(x) != std::string::npos) perigoso = true;
                }
                if (!g_area_do_teste && it.nome.find("Copiar") != std::string::npos) perigoso = true;
                if (perigoso) continue;
                alvo = &it;
                break;
            }
            if (!alvo) break;
            feitos.insert(alvo->nome);
            s.ClicaEm(Sessao::Centro(*alvo));
            if (Sessao::PopupDeCima() != cima) s.Tecla(ImGuiKey_Escape);
        }
    }
    UCHECK(g_erros_imgui.empty(), "Clicar em tudo em todas as cenas: nenhum erro de uso do ImGui");

    // Todas as cenas com o mouse passando por cima de tudo: nada pode reclamar dentro do ImGui
    for (const auto& c : Cenas()) {
        Sessao s(a, c, 1.0f, std::strncmp(c.nome, "login", 5) != 0);
        s.Quadros(5);
        const std::vector<ItemVisto> itens = g_itens;
        std::set<std::string> vistos;
        for (const ItemVisto& it : itens) {
            if (it.NaTela() && vistos.insert(it.janela + it.nome).second) s.VaiPara(Sessao::Centro(it));
        }
    }
    UCHECK(g_erros_imgui.empty(), "Mouse por cima de tudo em todas as cenas: nenhum erro de uso do ImGui");
    return g_falhas_ui;
}

// "Escolher arquivo" e "Salvar como" do Windows param a suíte até alguém fechar a janela: enquanto os testes clicam, elas
// são recusadas ao nascer e o app recebe a mesma resposta de quem apertou Cancelar
struct SemJanelasDoWindows {
    static inline int recusadas = 0;
    HHOOK gancho = SetWindowsHookExW(WH_CBT, [](int codigo, WPARAM wp, LPARAM lp) -> LRESULT {
        wchar_t classe[16] = {};
        if (codigo == HCBT_CREATEWND && GetClassNameW(reinterpret_cast<HWND>(wp), classe, 16) > 0 &&
            std::wcscmp(classe, L"#32770") == 0) {
            ++recusadas;
            return 1;
        }
        return CallNextHookEx(nullptr, codigo, wp, lp);
    }, nullptr, GetCurrentThreadId());
    ~SemJanelasDoWindows() { if (gancho) UnhookWindowsHookEx(gancho); }
};

} // namespace velox
// Chamado pelo main dos testes (e por --ui-interacao); devolve quantas falhas teve
int RunInterfaceTests(bool so_rapidos) {
    using namespace velox;
    g_falhas_ui = 0;
    UiVitrine::Alvo alvo;
    if (!alvo.Cria()) {
        std::fprintf(stderr, "  [FAIL] Interface: sem D3D11 para desenhar\n");
        return 1;
    }
    const PrivateClipboard area; // os cliques em "Copiar" (texto e foto) não encostam no que a pessoa tiver copiado
    g_area_do_teste = area.ok ? area.mine : nullptr;
    const SemJanelasDoWindows sem_janelas;
    std::vector<std::string> escolhidos;
    const bool escolheu = OpenAnyFilesDialog(nullptr, escolhidos);
    UCHECK(!escolheu && escolhidos.empty() && SemJanelasDoWindows::recusadas > 0,
           "Testes da interface não abrem a janela de escolher arquivo do Windows");
    UiVitrine::TestaInteracao(alvo);
    if (so_rapidos) return g_falhas_ui;
    UiVitrine::VarreCenas(alvo);
    UCHECK(ConfereLayoutDasCenas("") == 0, "Layout: nada cortado nem sobreposto em 100, 125 e 150%, na menor janela e com nomes compridos");
    return g_falhas_ui;
}

int ListaItensDaCena(const std::string& cena, const std::string& escala) {
    using namespace velox;
    UiVitrine::Alvo alvo;
    if (!alvo.Cria()) return 1;
    for (const auto& c : UiVitrine::Cenas()) {
        if (cena == c.nome) return UiVitrine::ListaItens(alvo, c, escala.empty() ? 1.0f : static_cast<float>(std::atoi(escala.c_str())) / 100.0f);
    }
    std::fprintf(stderr, "Cena não encontrada: %s\n", cena.c_str());
    return 1;
}
