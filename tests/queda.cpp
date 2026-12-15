// Quando o binário de testes cai, escreve o código da exceção, a thread e a pilha (módulo+offset).
// Queda intermitente some sob o gdb; com isto a própria rodada que caiu conta onde foi.
// Para achar a função do nosso .exe: addr2line -f -C -e build/gabcord_tests.exe 0x<endereço de link>.

#include <windows.h>

#include <cstdio>
#include <cstdint>

namespace {

void DescreveEndereco(DWORD64 pc, int i) {
    HMODULE mod = nullptr;
    char nome[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(static_cast<uintptr_t>(pc)), &mod) && mod) {
        GetModuleFileNameA(mod, nome, sizeof(nome));
    }
    const char* base = nome;
    for (const char* c = nome; *c; ++c) {
        if (*c == '\\') base = c + 1;
    }
    const DWORD64 off = mod ? pc - reinterpret_cast<DWORD64>(mod) : pc;
    std::printf("  #%02d %s+0x%llx (link 0x%llx)\n", i, base, static_cast<unsigned long long>(off),
                static_cast<unsigned long long>(0x140000000ULL + off));
}

LONG WINAPI FiltroDeQueda(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    std::printf("\n*** QUEDA: exceção 0x%08lX na thread %lu", er->ExceptionCode, GetCurrentThreadId());
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        std::printf(" (%s de 0x%llx)", er->ExceptionInformation[0] == 0 ? "leitura" : er->ExceptionInformation[0] == 1 ? "escrita" : "execução",
                    static_cast<unsigned long long>(er->ExceptionInformation[1]));
    }
    std::printf("\n");
#if defined(_M_X64) || defined(__x86_64__)
    CONTEXT ctx = *ep->ContextRecord;
    for (int i = 0; i < 48 && ctx.Rip != 0; ++i) {
        DescreveEndereco(ctx.Rip, i);
        DWORD64 image = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
        if (!fn) {
            // Função folha (ou pulo para um módulo já descarregado): o retorno está no topo da pilha
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(ctx.Rsp), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) break;
            ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
            ctx.Rsp += 8;
            continue;
        }
        void* handler = nullptr;
        DWORD64 frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx, &handler, &frame, nullptr);
    }
#endif
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 139);
    return EXCEPTION_EXECUTE_HANDLER;
}

} // namespace

void InstalaFiltroDeQueda() {
    SetUnhandledExceptionFilter(FiltroDeQueda);
}
