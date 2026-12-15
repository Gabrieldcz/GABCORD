#pragma once

#include <windows.h>

namespace velox {

enum class PowerMode {
    Unset,
    Normal,  // janela aberta sem call: o Windows decide
    Call,    // em call: CPU cheia e relógio de 1 ms mesmo minimizado, coberto ou na bandeja
    Economy, // no fundo sem call: núcleos econômicos e clock baixo (EcoQoS)
};

// O Windows 11 põe no modo econômico o processo sem janela visível e passa a ignorar o timeBeginPeriod dele:
// as threads de voz passavam a rodar em núcleo lento e a acordar de 15 em 15 ms com o app minimizado.
inline bool ApplyPowerMode(PowerMode mode) {
    PROCESS_POWER_THROTTLING_STATE st{};
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    if (mode == PowerMode::Call) {
        st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        st.StateMask = 0; // os dois desligados à força
    } else if (mode == PowerMode::Economy) {
        st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        st.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    }
    if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof(st))) return true;
    // Windows 10 não conhece a opção do relógio: tenta só a da velocidade
    st.ControlMask &= PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    return SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof(st)) != FALSE;
}

} // namespace velox
