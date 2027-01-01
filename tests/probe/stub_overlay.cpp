// gameoverlayrenderer.dll for the Direct3DCreate9 tests: hooks functions like an overlay does, with one
// pointer to continue with, no matter how many functions it has hooked.
#include <windows.h>
#include <cstring>

// Continues the function hooked last. On a page of its own, so that it can be made read-only.
__declspec(align(4096)) static struct
{
    void* original;
    BYTE rest[4096 - sizeof(void*)];
} g_pointer;
static DWORD g_hiddenOriginal;  // the same, unreadable for the loader
static int g_calls;

static void __cdecl Count(const char*) { ++g_calls; }
static void* __cdecl Hidden() { return (void*)~g_hiddenOriginal; }

static __declspec(naked) void* WINAPI Handler(UINT)
{
    __asm
    {
        push ebp
        mov ebp, esp
        push 0
        call Count
        mov eax, [g_pointer.original]
        add esp, 4
        push [ebp + 8]
        call eax
        pop ebp
        ret 4
    }
}

static __declspec(naked) void* WINAPI HiddenHandler(UINT)
{
    __asm
    {
        push ebp
        mov ebp, esp
        push 0
        call Count
        add esp, 4
        call Hidden
        push [ebp + 8]
        call eax
        pop ebp
        ret 4
    }
}

static void Jump(BYTE* from, const void* to)
{
    const DWORD displacement = (DWORD)((const BYTE*)to - from - 5);
    from[0] = 0xE9;
    memcpy(from + 1, &displacement, sizeof(displacement));
}

// Every function here starts with mov edi,edi; push ebp; mov ebp,esp, five bytes that can be moved.
extern "C" __declspec(dllexport) bool Hook(void* function, bool hidden)
{
    static const BYTE start[] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC };
    auto code = (BYTE*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    DWORD old;
    if (!code || memcmp(function, start, sizeof(start)) || !VirtualProtect(function, sizeof(start), PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(code, start, sizeof(start));
    Jump(code + sizeof(start), (BYTE*)function + sizeof(start));
    g_pointer.original = code;
    g_hiddenOriginal = ~(DWORD)code;
    Jump(code + 16, hidden ? HiddenHandler : Handler); // relay
    Jump((BYTE*)function, code + 16);
    VirtualProtect(function, sizeof(start), old, &old);
    FlushInstructionCache(GetCurrentProcess(), function, sizeof(start));
    return true;
}

extern "C" __declspec(dllexport) void MakePointerReadOnly()
{
    DWORD old;
    VirtualProtect(&g_pointer, sizeof(g_pointer), PAGE_READONLY, &old);
}

extern "C" __declspec(dllexport) int Calls() { return g_calls; }
