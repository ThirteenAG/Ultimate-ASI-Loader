// apphelp.dll for the Direct3DCreate9 tests: wraps the function like a Windows compatibility fix does.
// GetProcAddress returns the wrapper, the export table stays unchanged.
#include <windows.h>
#include <MinHook.h>
#include <cstring>

static void* g_functions[4];
static void** g_table = g_functions;
static int g_calls;
static decltype(&GetProcAddress) g_getProcAddress;

static __declspec(naked) void* WINAPI Wrapper(UINT)
{
    __asm
    {
        mov edi, edi
        push ebp
        mov ebp, esp
        push ecx
        mov eax, [g_table]
        push esi
        push [ebp + 8]
        mov esi, [eax + 8]
        inc [g_calls]
        call esi
        pop esi
        mov esp, ebp
        pop ebp
        ret 4
    }
}

// From the export table: Windows can give this process a wrapper of its own in GetProcAddress.
extern "C" __declspec(dllexport) void* Function(HMODULE d3d9)
{
    auto base = (BYTE*)d3d9;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto exports = (IMAGE_EXPORT_DIRECTORY*)(base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress);
    auto names = (DWORD*)(base + exports->AddressOfNames), functions = (DWORD*)(base + exports->AddressOfFunctions);
    auto ordinals = (WORD*)(base + exports->AddressOfNameOrdinals);
    for (DWORD i = 0; i < exports->NumberOfNames; ++i)
        if (!strcmp((const char*)base + names[i], "Direct3DCreate9")) return base + functions[ordinals[i]];
    return nullptr;
}

static FARPROC WINAPI GetProcAddressHook(HMODULE module, LPCSTR name)
{
    if (!HIWORD(name) || strcmp(name, "Direct3DCreate9") || module != GetModuleHandleW(L"d3d9.dll")) return g_getProcAddress(module, name);
    g_functions[2] = Function(module);
    return (FARPROC)Wrapper;
}

// Returns the wrapper.
extern "C" __declspec(dllexport) void* Wrap()
{
    if (MH_Initialize() != MH_OK || MH_CreateHookApi(L"kernel32", "GetProcAddress", (void*)GetProcAddressHook, (void**)&g_getProcAddress) != MH_OK ||
        MH_EnableHook(MH_ALL_HOOKS) != MH_OK) return nullptr;
    return (void*)Wrapper;
}

extern "C" __declspec(dllexport) int Calls() { return g_calls; }
