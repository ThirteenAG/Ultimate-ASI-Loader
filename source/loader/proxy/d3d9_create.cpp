// The built-in d3d8to9 makes a Direct3D 8 game call Direct3DCreate9, which two other parts can wrap:
// Windows gives games with the 8/16-bit color mode compatibility fix a wrapper from apphelp.dll, and the
// Steam Overlay puts a jump into the function. The overlay keeps one pointer to continue with. If it has
// hooked both the wrapper and the function, that pointer can lead back to the wrapper, and the two call
// each other until the stack is full. This happens when d3d9.dll is loaded after the overlay, so proxy.cpp
// loads it as early as it can. If the overlay was there before, and only then, the pointer is set to
// the function without the overlay's jump, so that every caller gets through: d3d8to9, and DirectShow when
// the game plays a video.
#ifndef _WIN64
#include "../core/loader.hpp"
#include "../core/log.hpp"
#include "../core/paths.hpp"
#include "../core/pe.hpp"
#include "../core/strings.hpp"
#include <windows.h>
#include <delayimp.h>
#include <hde/hde32.h>
#include <cstring>
#include <string>

namespace
{
    constexpr size_t kMaxInstruction = 15;
    constexpr size_t kEntrySize = 16; // room for the jump of a hook and the instructions it cuts

    // Everything here follows other modules' code and pointers, so nothing is read directly.
    template<class T>
    bool Read(uintptr_t address, T& value)
    {
        SIZE_T read = 0;
        return ReadProcessMemory(GetCurrentProcess(), (void*)address, &value, sizeof(value), &read) && read == sizeof(value);
    }

    bool Decode(uintptr_t address, hde32s& op)
    {
        BYTE code[kMaxInstruction + 1]{};
        SIZE_T size = kMaxInstruction, toPageEnd = 0x1000 - (address & 0xFFF), read = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), (void*)address, code, size, &read) &&
            (size <= toPageEnd || !ReadProcessMemory(GetCurrentProcess(), (void*)address, code, toPageEnd, &read))) return false;
        hde32_disasm(code, &op);
        return !(op.flags & F_ERROR) && op.len <= read;
    }

    bool IsIndirect(const hde32s& op) { return op.modrm_mod == 0 && op.modrm_rm == 5; } // [address]

    // Target of an unconditional jump, 0 for other instructions.
    uintptr_t JumpTarget(uintptr_t address, const hde32s& op)
    {
        uintptr_t target = 0;
        if (op.opcode == 0xE9) target = address + op.len + op.imm.imm32;
        else if (op.opcode == 0xEB) target = address + op.len + (signed char)op.imm.imm8;
        else if (op.opcode == 0xFF && op.modrm_reg == 4 && IsIndirect(op)) Read(op.disp.disp32, target);
        return target;
    }

    bool EndsCode(const hde32s& op) { return op.opcode == 0xC3 || op.opcode == 0xC2 || op.opcode == 0xCC; }

    uintptr_t FollowJumps(uintptr_t address)
    {
        hde32s op;
        for (int i = 0; i < 8 && Decode(address, op); ++i)
        {
            auto target = JumpTarget(address, op);
            if (!target) break;
            address = target;
        }
        return address;
    }

    // True if the code at from is the function, or a trampoline: the function's first instructions and a jump behind them.
    bool LeadsTo(uintptr_t from, uintptr_t function)
    {
        hde32s op;
        for (size_t i = 0, moved = 0; i < 16 && moved <= 2 * kEntrySize; ++i)
        {
            if (from >= function && from < function + kEntrySize) return true;
            if (!Decode(from, op) || EndsCode(op)) return false;
            auto target = JumpTarget(from, op);
            moved = target ? 0 : moved + op.len;
            from = target ? target : from + op.len;
        }
        return false;
    }

    enum class Next
    {
        Unknown,
        Function,
        Wrapper,
    };

    struct Value
    {
        uintptr_t value = 0;   // 0 if unknown
        uintptr_t address = 0; // where it was read

        static Value From(uintptr_t address)
        {
            Value v;
            if (Read(address, v.value)) v.address = address;
            return v;
        }
    };

    // Finds the function a hook continues with, by the pointers it calls. Conditional jumps aren't taken.
    Next FindNext(uintptr_t hook, uintptr_t wrapper, uintptr_t function, Value& pointer)
    {
        auto next = Next::Unknown;
        Value registers[8];
        hde32s op;
        for (int i = 0; i < 128 && Decode(hook, op) && !EndsCode(op); ++i)
        {
            Value value;
            if (op.opcode == 0xA1) // mov eax,[address]
            {
                registers[0] = Value::From(op.imm.imm32);
            }
            else if (op.opcode == 0x8B) // mov register,...
            {
                const uintptr_t displacement = op.flags & F_DISP8 ? (signed char)op.disp.disp8 : op.flags & F_DISP32 ? op.disp.disp32 : 0;
                if (op.modrm_mod == 3) value = registers[op.modrm_rm];
                else if (IsIndirect(op)) value = Value::From(displacement);
                else if (op.modrm_rm != 4 && registers[op.modrm_rm].value) value = Value::From(registers[op.modrm_rm].value + displacement);
                registers[op.modrm_reg] = value;
            }
            else if (op.opcode == 0xFF && (op.modrm_reg == 2 || op.modrm_reg == 4)) // call or jmp through a pointer
            {
                if (op.modrm_mod == 3) value = registers[op.modrm_rm];
                else if (IsIndirect(op)) value = Value::From(op.disp.disp32);
                if (value.value && LeadsTo(value.value, wrapper))
                {
                    pointer = value;
                    return Next::Wrapper;
                }
                if (value.value && LeadsTo(value.value, function)) next = Next::Function;
                if (op.modrm_reg == 4) break;
            }
            if (op.opcode == 0xE8 || (op.opcode == 0xFF && op.modrm_reg == 2)) registers[0] = registers[1] = registers[2] = {};

            auto target = JumpTarget(hook, op);
            hook = target ? target : hook + op.len;
        }
        return next;
    }

    bool IsIn(uintptr_t address, std::wstring_view fileName)
    {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)address, &module)) return false;
        auto path = ual::ModulePath(module);
        return ual::IEquals(std::wstring_view(path).substr(path.find_last_of(L"\\/") + 1), fileName);
    }

    // The function from the export table. GetProcAddress can return the wrapper.
    DWORD ExportRva(const ual::pe::Image& image, const char* name)
    {
        if (!image.Valid()) return 0;
        const auto& dir = image.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        const auto exports = image.At<IMAGE_EXPORT_DIRECTORY>(dir.VirtualAddress);
        if (!dir.Size || !image.Contains(exports, sizeof(*exports))) return 0;
        const auto names = image.At<DWORD>(exports->AddressOfNames), functions = image.At<DWORD>(exports->AddressOfFunctions);
        const auto ordinals = image.At<WORD>(exports->AddressOfNameOrdinals);
        for (DWORD i = 0; i < exports->NumberOfNames; ++i)
            if (!strcmp(image.At<char>(names[i]), name)) return functions[ordinals[i]];
        return 0;
    }

    // Reads the first bytes of a function from the module's file.
    bool ReadEntryFromFile(HMODULE module, DWORD rva, BYTE (&code)[kEntrySize])
    {
        HANDLE file = CreateFileW(ual::ModulePath(module).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY | SEC_IMAGE_NO_EXECUTE, 0, 0, nullptr);
        CloseHandle(file);
        if (!mapping) return false;
        auto view = (HMODULE)MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
        CloseHandle(mapping);
        if (!view) return false;

        const ual::pe::Image loaded(module), disk(view);
        bool same = loaded.Valid() && disk.Valid() && loaded.nt->FileHeader.TimeDateStamp == disk.nt->FileHeader.TimeDateStamp &&
                    loaded.nt->OptionalHeader.SizeOfImage == disk.nt->OptionalHeader.SizeOfImage && disk.Contains(disk.At<BYTE>(rva), sizeof(code));
        if (same) memcpy(code, disk.At<BYTE>(rva), sizeof(code));
        UnmapViewOfFile(view);
        return same;
    }

    // An entry that runs the function's own first instructions and continues behind the hook's jump.
    FARPROC MakeEntry(HMODULE module, uintptr_t function)
    {
        BYTE original[kEntrySize], current[kEntrySize];
        if (!ReadEntryFromFile(module, function - (uintptr_t)module, original) || !Read(function, current)) return nullptr;
        size_t changed = kEntrySize;
        while (changed && original[changed - 1] == current[changed - 1]) --changed;

        // Only whole instructions that work at any address can be moved.
        BYTE code[2 * kEntrySize]{};
        memcpy(code, original, sizeof(original));
        size_t size = 0;
        while (size < changed)
        {
            hde32s op;
            hde32_disasm(code + size, &op);
            if (op.flags & (F_ERROR | F_RELATIVE | F_IMM32 | F_DISP32) || EndsCode(op)) return nullptr;
            size += op.len;
        }
        if (size > kEntrySize) return nullptr;

        auto entry = (BYTE*)VirtualAlloc(nullptr, sizeof(code), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!entry) return nullptr;
        memcpy(entry, code, size);
        entry[size] = 0xE9;
        const DWORD displacement = (DWORD)(function - (uintptr_t)entry - 5);
        memcpy(entry + size + 1, &displacement, sizeof(displacement));
        DWORD old;
        VirtualProtect(entry, sizeof(code), PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), entry, sizeof(code));
        return (FARPROC)entry; // used until the process ends
    }

    const wchar_t* LoopMessage()
    {
        switch (PRIMARYLANGID(GetUserDefaultUILanguage()))
        {
            case LANG_FRENCH:
                return L"Le jeu ne peut pas démarrer : l’overlay Steam et un correctif de compatibilité de Windows pour les anciens jeux s’appellent mutuellement sans fin lors de la création de Direct3D 9.\n\nDétails : ";
            case LANG_GERMAN:
                return L"Das Spiel kann nicht starten: Das Steam-Overlay und eine Windows-Kompatibilitätskorrektur für alte Spiele rufen sich beim Erstellen von Direct3D 9 endlos gegenseitig auf.\n\nDetails: ";
            case LANG_ITALIAN:
                return L"Impossibile avviare il gioco: durante la creazione di Direct3D 9, l’overlay di Steam e una correzione di compatibilità di Windows per i vecchi giochi si richiamano a vicenda all’infinito.\n\nDettagli: ";
            case LANG_SPANISH:
                return L"El juego no puede iniciarse: al crear Direct3D 9, la interfaz de Steam y una corrección de compatibilidad de Windows para juegos antiguos se llaman mutuamente sin fin.\n\nDetalles: ";
            default:
                return L"The game can’t start: the Steam Overlay and a Windows compatibility fix for old games call each other endlessly when Direct3D 9 is created.\n\nDetails: ";
        }
    }

    // False if the pointer isn't a plain variable. Its memory protection is never changed.
    bool Redirect(const Value& pointer, FARPROC entry)
    {
        MEMORY_BASIC_INFORMATION memory{};
        if (!pointer.address || pointer.address % sizeof(LONG) || !VirtualQuery((void*)pointer.address, &memory, sizeof(memory)) ||
            (memory.Protect != PAGE_READWRITE && memory.Protect != PAGE_WRITECOPY)) return false;
        return InterlockedCompareExchange((LONG*)pointer.address, (LONG)entry, (LONG)pointer.value) == (LONG)pointer.value;
    }

    void OpenLog() { ual::log::EnsureOpen(ual::Self().dir + ual::Self().stem + L".log"); }

    void ReportLoop(HMODULE d3d9, uintptr_t wrapper, uintptr_t function)
    {
        OpenLog();
        UAL_LOG("Direct3DCreate9 calls itself endlessly: %s (Windows compatibility fix), %s (hooked by the Steam Overlay). "
                "Its first instructions couldn't be read from %ls.",
                ual::log::Describe((void*)wrapper).c_str(), ual::log::Describe((void*)function).c_str(), ual::ModulePath(d3d9).c_str());
        MessageBoxW(nullptr, (std::wstring(LoopMessage()) + ual::Self().dir + ual::Self().stem + L".log").c_str(), L"Ultimate ASI Loader",
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    }

    struct Chain
    {
        uintptr_t wrapper = 0, function = 0, hook = 0;
        Next next = Next::Function; // also without a wrapper or a hook
        Value pointer;
    };

    Chain Follow(HMODULE d3d9, const char* name)
    {
        Chain c;
        if (!ual::IEquals(ual::ModulePath(d3d9), ual::SystemDirectory() + L"d3d9.dll")) return c;
        c.wrapper = (uintptr_t)GetProcAddress(d3d9, name);
        const auto rva = ExportRva(ual::pe::Image(d3d9), name);
        if (!c.wrapper || !rva || !IsIn(c.wrapper, L"apphelp.dll")) return c;
        c.function = (uintptr_t)d3d9 + rva;
        c.hook = FollowJumps(c.function);
        if (c.hook != c.function && IsIn(c.hook, L"gameoverlayrenderer.dll")) c.next = FindNext(c.hook, c.wrapper, c.function, c.pointer);
        return c;
    }

    FARPROC WINAPI FindDirect3DCreate9(unsigned event, PDelayLoadInfo info)
    {
        if (event != dliNotePreGetProcAddress || !info->dlp.fImportByName || strcmp(info->dlp.szProcName, "Direct3DCreate9")) return nullptr;

        const auto d3d9 = info->hmodCur;
        const auto c = Follow(d3d9, "Direct3DCreate9");
        if (c.next == Next::Function) return nullptr;
        const auto describe = [](uintptr_t address) { return ual::log::Describe((void*)address); };
        if (c.next == Next::Unknown)
        {
            OpenLog();
            UAL_LOG("Direct3DCreate9 goes through %s and %s, hooked by %s. Couldn't find out where the hook continues.",
                    describe(c.wrapper).c_str(), describe(c.function).c_str(), describe(c.hook).c_str());
            return nullptr;
        }

        auto entry = MakeEntry(d3d9, c.function);
        if (!entry)
        {
            ReportLoop(d3d9, c.wrapper, c.function);
            ExitProcess(ERROR_CANCELLED);
        }
        const bool redirected = Redirect(c.pointer, entry);
        OpenLog();
        UAL_LOG("Direct3DCreate9: %s (Windows compatibility fix) and %s (hooked by the Steam Overlay) called each other. %s",
                describe(c.wrapper).c_str(), describe(c.function).c_str(),
                redirected ? "The overlay now continues with the function." : "Only d3d8to9 goes past them, the overlay's pointer isn't writable.");

        // Hooked the same way, with its own pointer
        if (const auto ex = Follow(d3d9, "Direct3DCreate9Ex"); ex.next == Next::Wrapper)
            if (auto entryEx = MakeEntry(d3d9, ex.function)) Redirect(ex.pointer, entryEx);
        return redirected ? nullptr : entry;
    }
}

// Called before the address of a delay loaded function is looked up. d3d9.dll is the only delay loaded DLL.
extern "C" const PfnDliHook __pfnDliNotifyHook2 = FindDirect3DCreate9;
#endif
