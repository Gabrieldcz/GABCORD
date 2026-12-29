#include "video/driver_thread_rescue.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace velox {

namespace {

constexpr DWORD kScanEveryMs = 15;
constexpr DWORD kLingerMs = 300;    // depois da última abertura: ainda socorre quem acabou de nascer
constexpr LONG kStatusLengthMismatch = static_cast<LONG>(0xC0000004L);
constexpr ULONG kSystemProcessInformation = 5;
constexpr ULONG kThreadStateReady = 1;

// Leiaute de SYSTEM_PROCESS_INFORMATION / SYSTEM_THREAD_INFORMATION (estável desde o Windows XP)
#ifdef _WIN64
constexpr size_t kProcPidOffset = 0x50, kProcThreadsOffset = 0x100, kThreadSize = 0x50;
constexpr size_t kThTidOffset = 0x30, kThBaseOffset = 0x3C, kThStateOffset = 0x44;
#else
constexpr size_t kProcPidOffset = 0x44, kProcThreadsOffset = 0xB8, kThreadSize = 0x40;
constexpr size_t kThTidOffset = 0x24, kThBaseOffset = 0x2C, kThStateOffset = 0x34;
#endif

using NtQuerySystemInformationFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);

// Nada aqui tem destrutor: a guardiã pode estar dormindo quando o processo termina
SRWLOCK g_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
int g_active = 0;
DWORD g_last_exit_ms = 0;
bool g_started = false;
NtQuerySystemInformationFn g_query = nullptr;
std::atomic<unsigned> g_rescued{0};

struct Raised {
    DWORD tid;
    HANDLE h;
    int before;
};

template <typename T>
T Read(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

void Restore(const Raised& r) {
    // Só desfaz o que ainda é nosso: se a própria thread mudou a prioridade nesse meio-tempo, fica a dela
    if (GetThreadPriority(r.h) == THREAD_PRIORITY_TIME_CRITICAL) SetThreadPriority(r.h, r.before);
    CloseHandle(r.h);
}

void RestoreAll(std::vector<Raised>& raised) {
    for (const auto& r : raised) Restore(r);
    raised.clear();
}

// Uma fotografia das threads do processo: sobe as ociosas que estão prontas sem CPU e devolve a prioridade de quem já
// rodou (só fica em alta quem ainda espera a vez; trabalho comprido do driver não passa a disputar o núcleo com o jogo)
void Scan(std::vector<uint8_t>& buf, std::vector<Raised>& raised) {
    if (!g_query) return;
    if (buf.empty()) buf.resize(512 * 1024);
    ULONG need = 0;
    LONG st = g_query(kSystemProcessInformation, buf.data(), static_cast<ULONG>(buf.size()), &need);
    for (int i = 0; i < 3 && st == kStatusLengthMismatch; ++i) {
        buf.resize(static_cast<size_t>(need) + 128 * 1024);
        st = g_query(kSystemProcessInformation, buf.data(), static_cast<ULONG>(buf.size()), &need);
    }
    if (st < 0) return;
    const uintptr_t me = GetCurrentProcessId();
    const DWORD self_tid = GetCurrentThreadId();
    const uint8_t* const end = buf.data() + buf.size();
    const uint8_t* threads = nullptr;
    ULONG n = 0;
    for (size_t off = 0; off + kProcThreadsOffset <= buf.size();) {
        const uint8_t* p = buf.data() + off;
        if (Read<uintptr_t>(p + kProcPidOffset) == me) {
            threads = p + kProcThreadsOffset;
            n = Read<ULONG>(p + 4);
            break;
        }
        const ULONG next = Read<ULONG>(p);
        if (next == 0) break;
        off += next;
    }
    if (!threads) return;
    auto ready_now = [&](DWORD tid) {
        for (ULONG i = 0; i < n; ++i) {
            const uint8_t* t = threads + static_cast<size_t>(i) * kThreadSize;
            if (t + kThreadSize > end) return false;
            if (static_cast<DWORD>(Read<uintptr_t>(t + kThTidOffset)) == tid) return Read<ULONG>(t + kThStateOffset) == kThreadStateReady;
        }
        return false;
    };
    for (size_t i = 0; i < raised.size();) {
        if (ready_now(raised[i].tid)) {
            ++i;
            continue;
        }
        Restore(raised[i]);
        raised[i] = raised.back();
        raised.pop_back();
    }
    for (ULONG i = 0; i < n; ++i) {
        const uint8_t* t = threads + static_cast<size_t>(i) * kThreadSize;
        if (t + kThreadSize > end) return;
        const DWORD tid = static_cast<DWORD>(Read<uintptr_t>(t + kThTidOffset));
        const LONG base = Read<LONG>(t + kThBaseOffset);
        const ULONG state = Read<ULONG>(t + kThStateOffset);
        if (tid == self_tid || base > 4 || state != kThreadStateReady) continue;
        bool known = false;
        for (const auto& r : raised) known = known || r.tid == tid;
        if (known) continue;
        HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
        if (!h) continue;
        const int before = GetThreadPriority(h);
        if (before != THREAD_PRIORITY_ERROR_RETURN && before < THREAD_PRIORITY_NORMAL &&
            SetThreadPriority(h, THREAD_PRIORITY_TIME_CRITICAL)) {
            raised.push_back({tid, h, before});
            g_rescued.fetch_add(1, std::memory_order_relaxed);
        } else {
            CloseHandle(h);
        }
    }
}

DWORD WINAPI GuardianMain(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    std::vector<uint8_t> buf;
    std::vector<Raised> raised;
    for (;;) {
        AcquireSRWLockExclusive(&g_lock);
        for (;;) {
            const bool lingering = g_active == 0 && GetTickCount() - g_last_exit_ms < kLingerMs;
            if (g_active > 0 || lingering) break;
            ReleaseSRWLockExclusive(&g_lock);
            RestoreAll(raised);
            std::vector<uint8_t>().swap(buf); // a lista de threads do sistema não fica ocupando memória
            AcquireSRWLockExclusive(&g_lock);
            if (g_active > 0) break;
            SleepConditionVariableSRW(&g_cv, &g_lock, INFINITE, 0);
        }
        ReleaseSRWLockExclusive(&g_lock);
        Scan(buf, raised);
        Sleep(kScanEveryMs);
    }
}

void StartGuardianLocked() {
    if (g_started) return;
    if (!g_query) {
        g_query = reinterpret_cast<NtQuerySystemInformationFn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
    }
    HANDLE th = CreateThread(nullptr, 64 * 1024, GuardianMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!th) return;
    CloseHandle(th);
    g_started = true;
}

} // namespace

void DriverThreadRescue::Prepare() {
    AcquireSRWLockExclusive(&g_lock);
    StartGuardianLocked();
    ReleaseSRWLockExclusive(&g_lock);
}

unsigned DriverThreadRescue::RescuedCount() {
    return g_rescued.load(std::memory_order_relaxed);
}

DriverThreadRescue::DriverThreadRescue() {
    AcquireSRWLockExclusive(&g_lock);
    StartGuardianLocked();
    ++g_active;
    ReleaseSRWLockExclusive(&g_lock);
    WakeConditionVariable(&g_cv);
}

DriverThreadRescue::~DriverThreadRescue() {
    AcquireSRWLockExclusive(&g_lock);
    if (g_active > 0) --g_active;
    if (g_active == 0) g_last_exit_ms = GetTickCount();
    ReleaseSRWLockExclusive(&g_lock);
}

} // namespace velox
