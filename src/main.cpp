// LoneEcho_bhaptics: bHaptics support for Lone Echo (PC VR).
//
// Built as winmm.dll next to loneecho.exe: the game imports winmm, so Windows loads this copy first. Every winmm call goes
// straight on to the real DLL in System32 (stubs.asm).
//
// This file finds the game's functions and hooks them; effects.cpp decides what to play. Every hooked call goes on to the
// original unchanged. No fixed addresses: the game's functions are found by the symbol names compiled into the exe, the two
// Wwise functions by their first bytes (unlike Lone Echo II this exe doesn't export them). What isn't found is logged and
// left out.
//
// The winmm pass-through and the GetProcAddress import hook are based on kotorvr/le2-mod-engine (MIT), the hooks use
// MinHook (BSD 2-clause).
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <minhook/include/MinHook.h>

#include "config.h"
#include "effects.h"
#include "haptics.h"
#include "log.h"
#include "symbol.h"
#include "version.h"

using namespace lebh;

// ------------------------------------------------------------------ winmm pass-through
struct WinmmName { const char* name; WORD ordinal; };
static const WinmmName k_winmm[] = {
#include "winmm_names.inc"
};
extern "C" { void* le_winmm_real[sizeof(k_winmm) / sizeof(k_winmm[0])]; }  // used by stubs.asm

static void ResolveRealWinmm()
{
    wchar_t path[MAX_PATH];
    GetSystemDirectoryW(path, MAX_PATH);
    wcscat_s(path, L"\\winmm.dll");
    HMODULE real = LoadLibraryW(path);
    for (size_t i = 0; real != nullptr && i < sizeof(k_winmm) / sizeof(k_winmm[0]); ++i)
        le_winmm_real[i] = (void*)GetProcAddress(real, k_winmm[i].name ? k_winmm[i].name
                                                                        : MAKEINTRESOURCEA(k_winmm[i].ordinal));
}

// ------------------------------------------------------------------ exe image
static uint8_t* g_exe;
static uint32_t g_exeSize;
static IMAGE_NT_HEADERS64* g_nt;

static uint32_t Rva(const void* p) { return (uint32_t)((const uint8_t*)p - g_exe); }

template <typename F>
static void ForSections(bool code, F f)
{
    auto* s = IMAGE_FIRST_SECTION(g_nt);
    for (int i = 0; i < g_nt->FileHeader.NumberOfSections; ++i)
    {
        const bool isCode = (s[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
        const uint32_t size = s[i].Misc.VirtualSize;
        if (isCode == code && (s[i].Characteristics & IMAGE_SCN_MEM_READ) && size > 64)
            f(g_exe + s[i].VirtualAddress, size, s[i]);
    }
}

// The game compiles every symbol name in as {uint64 hash, "OlPrEfIx", name}.
struct Symbol { uint64_t hash; const char* name; };
static const int kMaxSymbols = 65536;
static Symbol* g_symbols;
static int g_symbolCount;

static int CompareSymbols(const void* a, const void* b)
{
    uint64_t x = ((const Symbol*)a)->hash, y = ((const Symbol*)b)->hash;
    return x < y ? -1 : x > y ? 1 : 0;
}

static void ReadSymbols()
{
    g_symbols = (Symbol*)calloc(kMaxSymbols, sizeof(Symbol));
    if (g_symbols == nullptr)
        return;
    ForSections(false, [](uint8_t* p, uint32_t size, const IMAGE_SECTION_HEADER& s) {
        if (memcmp(s.Name, ".rdata", 6) != 0 && memcmp(s.Name, ".data", 5) != 0)
            return;
        for (uint32_t i = 8; i + 24 < size && g_symbolCount < kMaxSymbols; i += 8)
            if (memcmp(p + i, "OlPrEfIx", 8) == 0 && p[i + 8] >= 0x20 && p[i + 8] < 0x7f)
                g_symbols[g_symbolCount++] = { *(uint64_t*)(p + i - 8), (const char*)p + i + 8 };
    });
    qsort(g_symbols, g_symbolCount, sizeof(Symbol), CompareSymbols);
}

static const char* NameOf(uint64_t hash)
{
    int lo = 0, hi = g_symbolCount - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        if (g_symbols[mid].hash == hash)
            return g_symbols[mid].name;
        if (g_symbols[mid].hash < hash)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return "?";
}

// First `lea r64, [rip+x]` in the code that produces an address in [from, to]; `next` continues after an earlier hit.
static uint8_t* FindLea(const uint8_t* from, const uint8_t* to, const uint8_t* next = nullptr)
{
    uint8_t* found = nullptr;
    ForSections(true, [&](uint8_t* p, uint32_t size, const IMAGE_SECTION_HEADER&) {
        for (uint32_t i = 0; found == nullptr && i + 7 < size; ++i)
        {
            uint8_t* at = p + i;
            if (at <= next || (at[0] != 0x48 && at[0] != 0x4C) || at[1] != 0x8D || (at[2] & 0xC7) != 0x05)
                continue;
            const uint8_t* target = at + 7 + *(int32_t*)(at + 3);
            if (target >= from && target <= to)
                found = at;
        }
    });
    return found;
}

static uint8_t* FunctionStart(uint8_t* at);

// The function called right after the code loads this symbol: the game's "fire event" function.
static uint8_t* CallAfterSymbol(const char* symbol)
{
    for (int i = 0; i < g_symbolCount; ++i)
    {
        if (strcmp(g_symbols[i].name, symbol) != 0)
            continue;
        const uint8_t* hash = (const uint8_t*)g_symbols[i].name - 16;
        uint8_t* lea = nullptr;
        while ((lea = FindLea(hash, hash + 7, lea)) != nullptr)
            for (uint8_t* c = lea + 7; c < lea + 90; ++c)
            {
                if (c[0] != 0xE8)
                    continue;
                uint8_t* target = c + 5 + *(int32_t*)(c + 1);
                if (target > g_exe && target < g_exe + g_exeSize && FunctionStart(target) == target)
                    return target;
            }
    }
    return nullptr;
}

// Start of the function around `at`, following chained unwind info (the compiler splits functions into chunks).
static uint8_t* FunctionStart(uint8_t* at)
{
    DWORD64 base = 0;
    PRUNTIME_FUNCTION f = RtlLookupFunctionEntry((DWORD64)at, &base, nullptr);
    for (int depth = 0; f != nullptr && depth < 16; ++depth)
    {
        const uint8_t* info = (const uint8_t*)base + f->UnwindData;
        if (((info[0] >> 3) & 4) == 0)
            return (uint8_t*)base + f->BeginAddress;
        f = (PRUNTIME_FUNCTION)(info + 4 + 2 * ((info[2] + 1) & ~1));
    }
    return nullptr;
}

static uint8_t* FindFunctionWithText(const char* text)
{
    const size_t len = strlen(text);
    uint8_t* result = nullptr;
    ForSections(false, [&](uint8_t* p, uint32_t size, const IMAGE_SECTION_HEADER& s) {
        if (memcmp(s.Name, ".rdata", 6) != 0)
            return;
        for (uint32_t i = 0; result == nullptr && i + len < size; ++i)
            if (p[i] == (uint8_t)text[0] && memcmp(p + i, text, len) == 0)
                if (uint8_t* lea = FindLea(p + i, p + i))
                    result = FunctionStart(lea);
    });
    return result;
}

// The function the code around this text both calls and passes on as a pointer: how the game sets a sound parameter
// (a "real-time parameter" in Wwise).
static uint8_t* FindParameterSetter(const char* parameter)
{
    const size_t len = strlen(parameter) + 1;
    uint8_t* result = nullptr;
    ForSections(false, [&](uint8_t* p, uint32_t size, const IMAGE_SECTION_HEADER& s) {
        if (memcmp(s.Name, ".rdata", 6) != 0)
            return;
        for (uint32_t i = 16; result == nullptr && i + len < size; ++i)
        {
            // {uint32 Wwise id, "NdSyMbLpReFx", name}
            if (p[i] != (uint8_t)parameter[0] || memcmp(p + i, parameter, len) != 0 || memcmp(p + i - 12, "NdSyMbLpReFx", 12) != 0)
                continue;
            uint8_t* lea = FindLea(p + i - 16, p + i - 9);
            uint8_t* function = lea ? FunctionStart(lea) : nullptr;
            if (function == nullptr)
                continue;
            for (uint8_t* c = lea; result == nullptr && c < lea + 0x600; ++c)
            {
                if (c[0] != 0xE8)
                    continue;
                uint8_t* target = c + 5 + *(int32_t*)(c + 1);
                if (target <= g_exe || target >= g_exe + g_exeSize || FunctionStart(target) != target)
                    continue;
                for (uint8_t* at = nullptr; (at = FindLea(target, target, at)) != nullptr;)
                    if (at > function && at < lea + 0x600 && FunctionStart(at) == function)
                    {
                        result = target;
                        break;
                    }
            }
        }
    });
    return result;
}

// The only place in the code with these bytes ("??": any), or nullptr if there is none or more than one.
static uint8_t* FindBytes(const char* pattern)
{
    int bytes[96], count = 0;
    for (const char* c = pattern; *c != 0 && count < 96; c += (c[2] == ' ') ? 3 : 2)
        bytes[count++] = c[0] == '?' ? -1 : (int)strtol(std::string(c, 2).c_str(), nullptr, 16);
    uint8_t* found = nullptr;
    int hits = 0;
    ForSections(true, [&](uint8_t* p, uint32_t size, const IMAGE_SECTION_HEADER&) {
        for (uint32_t i = 0; i + count < size; ++i)
        {
            int k = 0;
            while (k < count && (bytes[k] < 0 || p[i + k] == bytes[k]))
                ++k;
            if (k == count)
            {
                found = p + i;
                ++hits;
            }
        }
    });
    return hits == 1 ? found : nullptr;
}

// ------------------------------------------------------------------ the game's event bus and the kill function
// Reached through stubs.asm, which saves every volatile register around these.
struct Regs { uint64_t rcx, rdx, r8, r9; float xmm[6][4]; };

extern "C" {
void le_stub_event_a();
void le_stub_event_b();
void le_stub_kill();
void le_stub_param();
void* le_original_event_a = nullptr;
void* le_original_event_b = nullptr;
void* le_original_kill = nullptr;
void* le_original_param = nullptr;
}

// [General] DebugLog=1: every event, except the ones that fire all the time, at most once per 200 ms.
static void LogEvent(const Regs* r)
{
    switch (r->rdx)
    {
    case ~0ull:
    case symbol("delegate_InteractModified"):
    case symbol("delegate_InteractChanged"):
    case symbol("delegate_Rising"):
    case symbol("delegate_Lowering"):
    case symbol("delegate_OnVisible"):
    case symbol("delegate_OnInvisible"):
    case symbol("delegate_PathReadyToUse"):
        return;
    }
    static std::atomic<uint64_t> last[4096];  // key in the high 40 bits, time / 64 ms in the low 24; races only cost a line
    const uint64_t h = (r->rdx ^ (r->r9 * 31)) * 0x9E3779B97F4A7C15ull;
    const uint64_t now = (GetTickCount64() >> 6) & 0xFFFFFF, key = h & ~0xFFFFFFull;
    std::atomic<uint64_t>& slot = last[h >> 52];
    const uint64_t old = slot.load(std::memory_order_relaxed);
    if ((old & ~0xFFFFFFull) == key && ((now - old) & 0xFFFFFF) < 3)
        return;
    slot.store(key | now, std::memory_order_relaxed);
    log::debug("event %s %016llx ref=%llx from=%s %llx", NameOf(r->rdx), (unsigned long long)r->rdx,
               (unsigned long long)r->r8, NameOf(r->r9), (unsigned long long)r->r9);
}

extern "C" void le_on_event_a(const Regs* r, const uint64_t*)
{
    if (log::debug_on())
        LogEvent(r);
    effects::on_event(r->rdx, r->r9);
}

extern "C" void le_on_event_b(const Regs* r, const uint64_t* stack) { le_on_event_a(r, stack); }

// The cause is a number here (a name in Lone Echo II). The names are the exe's own, in the same order.
extern "C" void le_on_kill(const Regs* r, const uint64_t*)
{
    static const char* const causes[] = {
        "creep", "spore", "radiation", "explosive radiation - cyst", "impact at high velocity", "crushing", "laser",
        "leaving safe boundaries", "suicide by cutter", "fury thruster", "scripting", "electrical", "emp" };
    const uint32_t cause = (uint32_t)r->r8;
    effects::on_kill(cause, cause < sizeof(causes) / sizeof(causes[0]) ? causes[cause] : "?");
}

// A sound parameter changes: rdx is its Wwise id, xmm2 the value. The Geiger counter gets the player's radiation every frame.
extern "C" void le_on_param(const Regs* r, const uint64_t*)
{
    const uint32_t id = (uint32_t)r->rdx;
    const float value = r->xmm[2][0];
    if (id == sound("R14_Radiation_Geiger"))
        effects::on_radiation(value);
    if (log::debug_on() && (id == sound("R14_Radiation_Geiger") || id == sound("R14_Radiation_Shield")))
    {
        static std::atomic<float> last[2] = { -1.0f, -1.0f };
        const bool shield = id == sound("R14_Radiation_Shield");
        const float old = last[shield].load(), change = value > old ? value - old : old - value;
        if (change > (shield ? 0.02f : 0.2f * old + 0.5f))
        {
            last[shield] = value;
            log::debug("%s %.3f", shield ? "radiation shield lost" : "radiation", value);
        }
    }
}

// ------------------------------------------------------------------ Wwise: sounds, and where the head is
typedef int (*SetListenerPositionFn)(const effects::Pose*, uint32_t);
typedef uint32_t (*PostEventFn)(uint32_t, uint64_t, uint32_t, void*, void*, uint32_t, void*, uint32_t);
static SetListenerPositionFn o_setListenerPosition;
static PostEventFn o_postEvent;

static int SetListenerPosition(const effects::Pose* pose, uint32_t listener)
{
    // Follows one listener. Another one takes over when that has been silent for a while (a menu or level change).
    static std::atomic<uint32_t> s_listener{~0u};
    static std::atomic<ULONGLONG> s_seen{0};
    const ULONGLONG now = GetTickCount64();
    if (listener != s_listener.load(std::memory_order_relaxed) && now - s_seen.load(std::memory_order_relaxed) > 500)
    {
        s_listener = listener;
        log::info("sound listener: %u", listener);
    }
    if (pose != nullptr && listener == s_listener.load(std::memory_order_relaxed))
    {
        s_seen.store(now, std::memory_order_relaxed);
        effects::on_head(*pose);
    }
    return o_setListenerPosition(pose, listener);
}

static uint32_t PostEvent(uint32_t id, uint64_t object, uint32_t flags, void* callback, void* cookie, uint32_t count,
                          void* sources, uint32_t playing)
{
    if (log::debug_on())
        log::debug("sound %08x on %llx", id, (unsigned long long)object);
    effects::on_sound(id);
    return o_postEvent(id, object, flags, callback, cookie, count, sources, playing);
}

// ------------------------------------------------------------------ Oculus runtime
struct HapticsBuffer { const uint8_t* samples; int count; int mode; };
typedef int (*SubmitFn)(void*, int, const HapticsBuffer*);
typedef int (*VibrateFn)(void*, int, float, float);
struct InputState { double time; uint32_t buttons, touches; };  // only the start of ovrInputState
typedef int (*InputFn)(void*, int, InputState*);
typedef FARPROC(WINAPI* GetProcAddressFn)(HMODULE, LPCSTR);
static SubmitFn o_submit;
static VibrateFn o_vibrate;
static InputFn o_input;
static GetProcAddressFn o_getProcAddress;

// Controller types: 1 left Touch, 2 right Touch.
static int SubmitVibration(void* session, int type, const HapticsBuffer* b)
{
    float level = 0;
    if (b != nullptr && b->samples != nullptr && b->count > 0 && b->count <= 1024)
    {
        for (int i = 0; i < b->count; ++i)
            level += b->samples[i];
        level /= 255.0f * b->count;
    }
    if (type == 1 || type == 2)
    {
        effects::on_rumble(type - 1, level);
        // [Controller] DirectVibration=1: the game streams sample buffers, which can keep playing late on a Quest. This
        // sends the same strength as a plain on/off vibration instead (idea: le2-mod-engine).
        if (g_config.direct_vibration && o_vibrate != nullptr)
        {
            static float s_last[2];
            static ULONGLONG s_sent[2];
            const int h = type - 1;
            const ULONGLONG now = GetTickCount64();
            const float change = level > s_last[h] ? level - s_last[h] : s_last[h] - level;
            if (change > 0.02f || (level < 0.01f && s_last[h] != 0) || (level >= 0.01f && now - s_sent[h] > 500))
            {
                const float a = level < 0.01f ? 0.0f : level;
                o_vibrate(session, type, a > 0 ? 1.0f : 0.0f, a);
                s_last[h] = a;
                s_sent[h] = now;
            }
            return 0;
        }
    }
    return o_submit(session, type, b);
}

static int SetVibration(void* session, int type, float frequency, float amplitude)
{
    if (type == 1 || type == 2)
        effects::on_rumble(type - 1, amplitude);
    return o_vibrate(session, type, frequency, amplitude);
}

// Only looks at X and A, which open the dialog menu. type: 1 left Touch, 2 right Touch, 3 both.
static int ReadInputState(void* session, int type, InputState* state)
{
    const int result = o_input(session, type, state);
    if (result >= 0 && state != nullptr)
    {
        static const uint32_t masks[2] = { 0x100, 0x1 };  // ovrButton_X, ovrButton_A
        static std::atomic<bool> s_down[2];
        for (int hand = 0; hand < 2; ++hand)
        {
            if ((type & (1 << hand)) == 0 || (type & ~3) != 0)
                continue;
            const bool down = (state->buttons & masks[hand]) != 0;
            if (s_down[hand].exchange(down) != down && down)
                effects::on_menu_button(hand);
        }
    }
    return result;
}

static FARPROC WINAPI HookGetProcAddress(HMODULE module, LPCSTR name)
{
    FARPROC real = o_getProcAddress(module, name);
    if (real == nullptr || ((ULONG_PTR)name >> 16) == 0 || strncmp(name, "ovr_", 4) != 0)
        return real;
    if (strcmp(name, "ovr_GetInputState") == 0)
    {
        o_input = (InputFn)real;
        return (FARPROC)&ReadInputState;
    }
    if (strcmp(name, "ovr_SetControllerVibration") == 0)
    {
        o_vibrate = (VibrateFn)real;
        return (FARPROC)&SetVibration;
    }
    if (strcmp(name, "ovr_SubmitControllerVibration") == 0)
    {
        o_submit = (SubmitFn)real;
        log::info("watching controller vibration");
        return (FARPROC)&SubmitVibration;
    }
    return real;
}

static bool HookImport()
{
    const auto& dir = g_nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0)
        return false;
    for (auto* d = (IMAGE_IMPORT_DESCRIPTOR*)(g_exe + dir.VirtualAddress); d->Name != 0; ++d)
    {
        if (_stricmp((const char*)(g_exe + d->Name), "KERNEL32.dll") != 0 || d->OriginalFirstThunk == 0)
            continue;
        auto* names = (IMAGE_THUNK_DATA64*)(g_exe + d->OriginalFirstThunk);
        auto* iat = (IMAGE_THUNK_DATA64*)(g_exe + d->FirstThunk);
        for (; names->u1.AddressOfData != 0; ++names, ++iat)
        {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal))
                continue;
            if (strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(g_exe + names->u1.AddressOfData))->Name, "GetProcAddress") != 0)
                continue;
            DWORD old;
            if (!VirtualProtect(&iat->u1.Function, 8, PAGE_READWRITE, &old))
                return false;
            o_getProcAddress = (GetProcAddressFn)iat->u1.Function;
            iat->u1.Function = (ULONGLONG)&HookGetProcAddress;
            VirtualProtect(&iat->u1.Function, 8, old, &old);
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------ start-up
static void Hook(const char* label, void* target, void* detour, void** original)
{
    if (target == nullptr)
    {
        log::error("not found in this version of the game: %s", label);
        return;
    }
    MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s == MH_OK)
        s = MH_QueueEnableHook(target);
    if (s == MH_OK)
        log::info("hooked %s at +0x%x", label, Rva(target));
    else
        log::error("could not hook %s at +0x%x: %s", label, Rva(target), MH_StatusToString(s));
}

static std::wstring g_dir;  // bin\win7\LoneEcho_bhaptics\ (with the backslash)

static DWORD WINAPI Worker(LPVOID)
{
    load_config(g_dir + L"LoneEcho_bhaptics.ini");
    log::set_debug(g_config.debug_log);
    const bool started = haptics::start(g_dir + L"bhaptics_library.dll", g_config.app_id, g_config.api_key);
    if (!started)
        log::error("no haptics: see above. The game runs normally.");
    bool greeted = false;
    for (int n = 0;; ++n)
    {
        Sleep(10);
        effects::tick();
        if (n % 50 != 0)
            continue;
        if (started && !greeted && haptics::connected())
        {
            greeted = true;
            log::info("connected to the bHaptics Player");
            haptics::play("Heartbeat");
        }
        log::flush();
    }
}

// Runs before any of the game's code, so nothing here may load a DLL or wait for a thread.
static void Start()
{
    CreateDirectoryW(g_dir.c_str(), nullptr);
    log::open(g_dir + L"LoneEcho_bhaptics.log");
    g_exe = (uint8_t*)GetModuleHandleW(nullptr);
    g_nt = (IMAGE_NT_HEADERS64*)(g_exe + ((IMAGE_DOS_HEADER*)g_exe)->e_lfanew);
    g_exeSize = g_nt->OptionalHeader.SizeOfImage;
    log::info("LoneEcho_bhaptics " LEBH_VERSION_STRING ", loneecho.exe timestamp %08lX", g_nt->FileHeader.TimeDateStamp);
    ReadSymbols();
    if (MH_Initialize() != MH_OK)
    {
        log::error("MinHook failed to start: no haptics");
        log::flush();
        return;
    }
    uint8_t* a = CallAfterSymbol("delegate_Killed");
    if (a != CallAfterSymbol("delegate_BoostOn"))
        a = nullptr;  // two callers must agree
    uint8_t* b = CallAfterSymbol("event_sound_player_collision");
    Hook("event bus A", a, (void*)&le_stub_event_a, &le_original_event_a);
    if (b == nullptr || b != a)
        Hook("event bus B", b, (void*)&le_stub_event_b, &le_original_event_b);
    Hook("player kill", FindFunctionWithText("You have died from %s to the %s."), (void*)&le_stub_kill, &le_original_kill);
    Hook("sound parameters", FindParameterSetter("R14_Radiation_Geiger"), (void*)&le_stub_param, &le_original_param);
    Hook("Wwise PostEvent",
         FindBytes("48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 4C 89 74 24 20 41 57 48 83 EC 60 45 33 D2 49 8B F1 41 8B E8 "
                   "4C 8B F2 44 8B F9 44 39 94 24 98 00 00 00"),
         (void*)&PostEvent, (void**)&o_postEvent);
    Hook("Wwise SetListenerPosition",
         FindBytes("48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 8B F2 48 8B E9 E8 ?? ?? ?? ?? 48 8B 0D ?? ?? "
                   "?? ?? BA 10 00 00 00 44 0F B7 C0 E8 ?? ?? ?? ?? F3 0F 10 5D 10"),
         (void*)&SetListenerPosition, (void**)&o_setListenerPosition);
    const MH_STATUS s = MH_ApplyQueued();
    if (s != MH_OK)
        log::error("MinHook: %s", MH_StatusToString(s));
    if (!HookImport())
        log::error("GetProcAddress import not found: grabs and bumps play at a fixed strength");
    log::flush();
    if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr))
        CloseHandle(t);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason != DLL_PROCESS_ATTACH)
        return TRUE;
    DisableThreadLibraryCalls(module);
    ResolveRealWinmm();
    wchar_t path[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* file = wcsrchr(path, L'\\');
    if (file == nullptr || _wcsicmp(file + 1, L"loneecho.exe") != 0)
        return TRUE;  // another program in this folder (the crash reporter): pass-through only
    file[1] = 0;
    g_dir = std::wstring(path) + L"LoneEcho_bhaptics\\";
    if (wcsstr(GetCommandLineW(), L"-nomods") == nullptr)
        Start();
    return TRUE;
}
