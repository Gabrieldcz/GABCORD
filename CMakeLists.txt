cmake_minimum_required(VERSION 3.24)
project(GABCORD VERSION 1.10.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32)
    enable_language(RC)
    add_compile_definitions(
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
    )
endif()

# Cada função na sua seção: o ligador joga fora as que ninguém usa (Mbed TLS, Opus e ImGui vêm inteiros)
if(MINGW)
    add_compile_options(-ffunction-sections -fdata-sections)
endif()

# Nenhum caminho da máquina de quem compila vai para dentro do exe: o __FILE__ do nosso código e das dependências
# (Opus e Mbed TLS deixavam "C:/Users/<nome>/..." nos textos de erro). Vale para tudo que vem depois, deps incluídas.
# O último mapa que casa é o que vale: primeiro a pasta do usuário, depois as pastas do projeto e das dependências.
if(NOT MSVC)
    set(gabcord_prefix_maps "")
    foreach(gabcord_home_var USERPROFILE HOME)
        if(DEFINED ENV{${gabcord_home_var}} AND NOT "$ENV{${gabcord_home_var}}" STREQUAL "")
            file(TO_CMAKE_PATH "$ENV{${gabcord_home_var}}" gabcord_home)
            list(APPEND gabcord_prefix_maps "-ffile-prefix-map=${gabcord_home}=~")
        endif()
    endforeach()
    foreach(gabcord_dep IMGUI MBEDTLS NLOHMANN_JSON OPUS RNNOISE)
        if(FETCHCONTENT_SOURCE_DIR_${gabcord_dep})
            file(TO_CMAKE_PATH "${FETCHCONTENT_SOURCE_DIR_${gabcord_dep}}" gabcord_dep_dir)
            string(TOLOWER "${gabcord_dep}" gabcord_dep_name)
            list(APPEND gabcord_prefix_maps "-ffile-prefix-map=${gabcord_dep_dir}=deps/${gabcord_dep_name}")
        endif()
    endforeach()
    list(APPEND gabcord_prefix_maps
        "-ffile-prefix-map=${CMAKE_BINARY_DIR}=build"
        "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=gabcord")
    add_compile_options(${gabcord_prefix_maps})
endif()

include(FetchContent)

# nlohmann/json (compartilhado entre o desktop Windows e o servidor dedicado Linux)
find_package(nlohmann_json 3.11 QUIET)
if(NOT nlohmann_json_FOUND)
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    set(JSON_Install OFF CACHE INTERNAL "")
    FetchContent_Declare(
        nlohmann_json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG        v3.11.3
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(nlohmann_json)
endif()

# Mbed TLS 3.6 (TLS 1.2/1.3 no canal TCP e ChaCha20-Poly1305 na voz/vídeo UDP; mesmo código no Windows e no Linux)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    mbedtls
    GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
    GIT_TAG        v3.6.8
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(mbedtls)

# Xiph libopus v1.5.2 (codec de latência ultrabaixa: voz/stream no cliente e o bot de música no servidor)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG        v1.5.2
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(opus)

if(WIN32)
    # 1. Dear ImGui v1.91.9 (interface immediate-mode acelerada por GPU, sem o peso de Electron/Chromium)
    FetchContent_Declare(
        imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG        v1.91.9
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(imgui)

    add_library(velox_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
    )
    target_include_directories(velox_imgui PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
    target_link_libraries(velox_imgui PUBLIC d3d11 dxgi dwmapi)
    # Emojis acima de U+FFFF (😀 🔥 👍...) precisam de ImWchar de 32 bits
    target_compile_definitions(velox_imgui PUBLIC IMGUI_USE_WCHAR32)

    # O mesmo ImGui com os ganchos de teste: avisa cada botão e campo desenhado (nome, posição, janela), para os
    # testes clicarem e digitarem como uma pessoa. Só o gabcord_tests usa; o GABCORD.exe fica com o de cima.
    get_target_property(gabcord_imgui_fontes velox_imgui SOURCES)
    add_library(velox_imgui_testes STATIC EXCLUDE_FROM_ALL ${gabcord_imgui_fontes})
    target_include_directories(velox_imgui_testes PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
    target_link_libraries(velox_imgui_testes PUBLIC d3d11 dxgi dwmapi)
    target_compile_definitions(velox_imgui_testes PUBLIC IMGUI_USE_WCHAR32 IMGUI_ENABLE_TEST_ENGINE)

    # 3. Xiph/Mozilla RNNoise v0.1.1 (supressão de ruído por rede neural GRU embutida e VAD neural)
    FetchContent_Declare(
        rnnoise
        GIT_REPOSITORY https://github.com/xiph/rnnoise.git
        GIT_TAG        v0.1.1
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(rnnoise)

    add_library(velox_rnnoise STATIC
        ${rnnoise_SOURCE_DIR}/src/celt_lpc.c
        ${rnnoise_SOURCE_DIR}/src/denoise.c
        ${rnnoise_SOURCE_DIR}/src/kiss_fft.c
        ${rnnoise_SOURCE_DIR}/src/pitch.c
        ${rnnoise_SOURCE_DIR}/src/rnn.c
        ${rnnoise_SOURCE_DIR}/src/rnn_data.c
    )
    target_include_directories(velox_rnnoise
        PUBLIC  ${rnnoise_SOURCE_DIR}/include
        PRIVATE ${rnnoise_SOURCE_DIR}/src
    )
    if(MSVC)
        target_compile_options(velox_rnnoise PRIVATE /O2 /W0)
    else()
        target_compile_options(velox_rnnoise PRIVATE -O3 -w)
    endif()
endif()

function(gabcord_apply_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /utf-8 /EHsc)
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
            -finput-charset=UTF-8 -fexec-charset=UTF-8
            -O3
        )
    endif()
endfunction()

# Protocolo compartilhado, rede dual-stack, autenticação e travessia de NAT
if(WIN32)
    add_library(velox_common STATIC
        src/common/app_paths.cpp
        src/common/protocol.cpp
        src/common/net_socket.cpp
        src/common/nat_traversal.cpp
        src/common/rudp_tunnel.cpp
        src/common/cloud_relay.cpp
        src/common/auth_crypto.cpp
        src/common/supabase_client.cpp
        src/common/secure_channel.cpp
        src/common/chat_extras.cpp
        src/common/global_keys.cpp
    )
    target_include_directories(velox_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(velox_common PUBLIC mbedtls mbedx509 mbedcrypto nlohmann_json::nlohmann_json ws2_32 iphlpapi advapi32 avrt bcrypt winhttp secur32 crypt32 shell32 ole32)
else()
    find_package(OpenSSL REQUIRED)
    find_package(CURL REQUIRED)
    find_package(Threads REQUIRED)
    add_library(velox_common STATIC
        src/common/app_paths.cpp
        src/common/protocol.cpp
        src/common/net_socket.cpp
        src/common/nat_traversal.cpp
        src/common/rudp_tunnel.cpp
        src/common/cloud_relay_linux.cpp
        src/common/auth_crypto_linux.cpp
        src/common/supabase_client_linux.cpp
        src/common/secure_channel.cpp
        src/common/chat_extras.cpp
    )
    target_include_directories(velox_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(velox_common PUBLIC mbedtls mbedx509 mbedcrypto nlohmann_json::nlohmann_json OpenSSL::Crypto CURL::libcurl Threads::Threads)
endif()
gabcord_apply_warnings(velox_common)

# Núcleo de servidor reutilizável (linkado tanto pelo gabcord_server QUANTO pelo GABCORD.exe do Windows)
add_library(velox_server_core STATIC
    src/server/velox_server.cpp
    src/server/velox_server_bot.cpp
    src/server/velox_server_soundboard.cpp
    src/server/velox_server_extras.cpp
    src/server/velox_server_diario.cpp
    src/server/music_bot.cpp
)
target_include_directories(velox_server_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(velox_server_core PUBLIC velox_common opus)
gabcord_apply_warnings(velox_server_core)

# Executável de servidor headless independente (Windows + Linux ARM64/x86_64)
add_executable(gabcord_server
    src/server/server_main.cpp
)
target_link_libraries(gabcord_server PRIVATE velox_server_core)
if(MINGW)
    target_link_options(gabcord_server PRIVATE -static)
endif()
gabcord_apply_warnings(gabcord_server)

if(WIN32)
# Motor de áudio (captura/loopback/renderização WASAPI + denoiser neural/VAD/EQ/AGC do RNNoise + sons de call + mensagens de voz + Opus)
add_library(velox_audio STATIC
    src/audio/audio_dsp.cpp
    src/audio/sound_effects.cpp
    src/audio/soundboard.cpp
    src/audio/voice_note.cpp
    src/audio/wasapi_audio.cpp
)
target_include_directories(velox_audio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(velox_audio PUBLIC velox_common opus velox_rnnoise ole32 avrt mmdevapi winmm ksuser mfplat mfreadwrite mfuuid)
gabcord_apply_warnings(velox_audio)

# Motor de vídeo (DXGI Desktop Duplication + D3D11 VideoProcessor + H.264/HEVC por hardware via MF + transporte de vídeo UDP)
add_library(velox_video STATIC
    src/video/screen_capture.cpp
    src/video/video_processor.cpp
    src/video/mf_encoder.cpp
    src/video/mf_decoder.cpp
    src/video/video_transport.cpp
    src/video/camera_capture.cpp
    src/video/driver_thread_rescue.cpp
)
target_include_directories(velox_video PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(velox_video PUBLIC
    velox_common
    d3d11
    dxgi
    d3dcompiler
    mfplat
    mfuuid
    mf
    mfreadwrite
    ole32
    strmiids
    winmm
)
gabcord_apply_warnings(velox_video)

# Executável do cliente desktop: GABCORD.exe (com ícone do app em várias resoluções e metadados de versão embutidos)
add_executable(GABCORD WIN32
    src/client/client_config.cpp
    src/client/media_cache.cpp
    src/client/client_core.cpp
    src/client/client_camera.cpp
    src/client/client_core_soundboard.cpp
    src/client/client_core_extras.cpp
    src/client/client_extras_config.cpp
    src/client/chat_rows.cpp
    src/client/friend_list.cpp
    src/client/voice_note_cache.cpp
    src/client/chat_text.cpp
    src/client/wrapped_input.cpp
    src/client/app_updater.cpp
    src/client/app_ui.cpp
    src/client/app_ui_soundboard.cpp
    src/client/app_ui_extras.cpp
    src/client/client_main.cpp
    src/client/gabcord.rc
)
target_include_directories(GABCORD PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/assets
)
target_link_libraries(GABCORD PRIVATE
    velox_common
    velox_server_core
    velox_audio
    velox_video
    velox_imgui
    dwmapi
    gdi32
    imm32
    psapi
    shell32
    uuid
    windowscodecs
    comdlg32
)
if(MINGW)
    # -s tira do executável a tabela de símbolos; os endereços de um [CRASH] se resolvem pelo GABCORD.map
    target_link_options(GABCORD PRIVATE -static -s -Wl,--gc-sections -Wl,-Map,GABCORD.map)
endif()
gabcord_apply_warnings(GABCORD)

# Executor dos testes de verificação
add_executable(gabcord_tests
    tests/velox_tests.cpp
    tests/recursos_tests.cpp
  tests/texto_tests.cpp
    tests/midia_tests.cpp
    tests/queda.cpp
    tests/carga_tests.cpp
    tests/chamada_tests.cpp
    tests/servidor_externo_tests.cpp
    tests/resistencia_tests.cpp
    tests/nucleo_tests.cpp
    tests/filho_tests.cpp
    tests/rede_tests.cpp
    tests/ui_vitrine.cpp
    tests/leveza_tests.cpp
    tests/seguranca_tests.cpp
    tests/economia_tests.cpp
    tests/medidas_tests.cpp
    src/client/app_ui.cpp
    src/client/app_ui_soundboard.cpp
    src/client/app_ui_extras.cpp
    src/client/client_config.cpp
    src/client/media_cache.cpp
    src/client/client_core.cpp
    src/client/client_camera.cpp
    src/client/client_core_soundboard.cpp
    src/client/client_core_extras.cpp
    src/client/client_extras_config.cpp
    src/client/chat_rows.cpp
    src/client/friend_list.cpp
    src/client/voice_note_cache.cpp
    src/client/chat_text.cpp
    src/client/wrapped_input.cpp
    src/client/app_updater.cpp
)
target_include_directories(gabcord_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/assets
)
target_link_libraries(GABCORD PRIVATE version)

target_compile_definitions(gabcord_tests PRIVATE GABCORD_TEST_DATA="${CMAKE_SOURCE_DIR}/tests/dados")
target_link_libraries(gabcord_tests PRIVATE
    velox_imgui_testes
    velox_common
    velox_server_core
    velox_audio
    velox_video
    gdi32
    psapi
    shell32
    uuid
    windowscodecs
    comdlg32
)
if(MINGW)
    target_link_options(gabcord_tests PRIVATE -static)
endif()
gabcord_apply_warnings(gabcord_tests)
# Prova de carga do servidor (ferramenta de medição: só compila quando pedem --target gabcord_carga)
add_executable(gabcord_carga EXCLUDE_FROM_ALL tests/servidor_carga.cpp)
target_link_libraries(gabcord_carga PRIVATE velox_server_core psapi winmm)
if(MINGW)
    target_link_options(gabcord_carga PRIVATE -static)
endif()
gabcord_apply_warnings(gabcord_carga)
endif()
