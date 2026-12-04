# GABCORD — Call Ultra-Leve estilo Discord + Tela 4K @ 120 FPS (Sem Radmin / Sem ZeroTier)

Software nativo de voz, chat por servidores e compartilhamento de tela até **4K @ 120 FPS**, escrito em **C++20 + Direct3D 11 + Dear ImGui + WASAPI + Opus 48 kHz + Windows Media Foundation (NVENC / AMF / QuickSync)**.

## Destaques
- **Conexão direta por link (`gabcord://join/...`), sem Radmin nem ZeroTier**:
  - **Dual-Stack IPv4 + IPv6** no TCP e no SFU UDP.
  - **UPnP IGD automático**: abre e fecha automaticamente as portas TCP/UDP no roteador ao hospedar um servidor.
  - **Descoberta de IP público via STUN (RFC 5389)** + **IPv6 público global direto** (contorna CGNAT IPv4 em fibra residencial).
  - **Happy Eyeballs**: ao colar ou clicar em um link `gabcord://join/...`, o cliente testa em paralelo LAN, IPv6 público e IPv4 público (UPnP) e conecta pela rota mais rápida.
  - Registro automático do protocolo `gabcord://` no Windows (`HKCU`) com entrega single-instance via `WM_COPYDATA`.
- **Interface profissional inspirada no Discord atual**:
  - Paleta Onyx/Ash (`#121214` / `#1A1A1E` / `#202126`) integrada à barra de título nativa do Windows 11 (`DWMWA_CAPTION_COLOR`), logo própria embutida no `.exe` e na interface, ícones vetoriais desenhados na GPU, dock flutuante de voz/perfil, chat agrupado com avatares e palco de stream com modo cinema.
- **Áudio de alta clareza (falar e ouvir)**:
  - WASAPI 48 kHz (`Pro Audio`), **Opus 1.5.2** (32–128 kbps voz + FEC/PLC; 160 kbps estéreo para áudio do jogo via WASAPI Loopback), filtro passa-alta 80 Hz, supressor espectral de ruído STFT Wiener, AGC + limiter suave, VAD/PTT, teste de microfone e volume individual por amigo (`0%–200%`).
- **Compartilhamento de tela até 4K @ 120 FPS (Zero-Copy GPU)**:
  - Quem transmite escolhe monitor, resolução (**HD 720p**, **Full HD 1080p**, **2K 1440p**, **4K 2160p** ou **Nativo**), FPS (**30 / 60 / 90 / 120**), codec (**H.264** ou **HEVC**) e bitrate.

## Segurança
- **Conexão criptografada (TLS 1.2)** entre o app e o servidor, com a chave do servidor oficial conferida pelo app (ninguém se passa pelo servidor no meio do caminho).
- **Voz e vídeo criptografados (AES-256-GCM)** com chave própria de cada sessão e bloqueio de pacotes repetidos ou falsos.
- **Login obrigatório**: sem conta não se vê nada; mensagens, arquivos e transmissões só para quem é membro do servidor.
- **Atualização automática** (a partir da v1.2): quando sai versão nova, aparece "Atualizar agora"; o app baixa da release oficial do GitHub, confere o SHA-256 informado pelo servidor e reabre sozinho.
- **Banco (Supabase) com RLS**: e-mails não ficam visíveis para outros usuários; cada um só lê os dados dos servidores de que participa.

## Compilação (Windows x64 — CMake + Ninja + MinGW-w64 ou MSVC)
```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Binários portáteis (sem DLLs externas) gerados em `build/`:
- `build/GABCORD.exe` — Aplicativo desktop completo com logo oficial e criação de servidor + link de convite integrados.
- `build/gabcord_server.exe` — Servidor headless opcional para VPS/PC dedicado.
- `build/gabcord_tests.exe` — Suíte de verificação (protocolo, DSP/Opus, SFU dual-stack, links `gabcord://`, STUN/IPv6 e GPU 1080p60 + 4K120).
