#include "report.hpp"
#include <tlhelp32.h>
#include <psapi.h>
#include <intrin.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <locale.h>
#include <winternl.h>
#include <type_traits>
#include <initializer_list>
#include <ctime>

namespace crashdump::detail
{
    bool (*volatile g_codeDescriber)(const void* address, char* out, size_t size) = nullptr;

    // Writer

    void Writer::Reset(char* buffer, size_t capacity)
    {
        buf = buffer;
        cap = capacity;
        len = 0;
        flushed = 0;
        truncated = false;
        if (cap) buf[0] = '\0';
    }

    void Writer::VPrintf(const char* fmt, va_list ap)
    {
        if (!buf || len + 1 >= cap)
        {
            truncated = true;
            return;
        }
        // The static CRT is in the "C" locale, where %ls fails for characters above U+00FF and the whole
        // call returns -1. A UTF-8 locale makes %ls produce UTF-8 like Wide() does.
        static _locale_t utf8 = _create_locale(LC_ALL, ".UTF8");
        int n = utf8 ? _vsnprintf_s_l(buf + len, cap - len, _TRUNCATE, fmt, utf8, ap) : _vsnprintf_s(buf + len, cap - len, _TRUNCATE, fmt, ap);
        if (n < 0)
        {
            // truncated, or an encoding error: keep what was written and only declare the buffer full when it is
            len += strnlen(buf + len, cap - len);
            if (len + 1 >= cap)
            {
                len = cap - 1;
                truncated = true;
            }
        }
        else
            len += (size_t)n;
    }

    void Writer::Printf(const char* fmt, ...)
    {
        va_list ap;
        va_start(ap, fmt);
        VPrintf(fmt, ap);
        va_end(ap);
    }

    void Writer::Line(const char* fmt, ...)
    {
        va_list ap;
        va_start(ap, fmt);
        VPrintf(fmt, ap);
        va_end(ap);
        NewLine();
    }

    void Writer::Raw(const char* s)
    {
        Printf("%s", s);
    }

    void Writer::Wide(const wchar_t* s, int count)
    {
        if (!s || !buf) return;
        if (len + 1 >= cap)
        {
            truncated = true;
            return;
        }
        int n = WideCharToMultiByte(CP_UTF8, 0, s, count, buf + len, (int)(cap - len - 1), nullptr, nullptr);
        if (n <= 0 && (count != 0 && (count > 0 || *s)))
        {
            truncated = GetLastError() == ERROR_INSUFFICIENT_BUFFER;
            return;
        }
        if (count < 0 && n > 0) --n; // drop the terminating null
        len += (size_t)n;
        buf[len] = '\0';
    }

    void Writer::Flush()
    {
        if (sink && len > flushed) sink(buf + flushed, len - flushed, sinkContext);
        flushed = len;
    }

    void Writer::Heading(const char* title)
    {
        Flush();
        NewLine();
        Line("%s", title);
        size_t n = strlen(title);
        char line[128];
        n = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
        memset(line, '-', n);
        line[n] = '\0';
        Line("%s", line);
    }

    // DbgHelp

    bool DbgHelp::Load()
    {
        wchar_t path[MAX_PATH];
        UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (!n || n + 13 >= MAX_PATH) return false;
        wcscat_s(path, L"\\dbghelp.dll");
        dll = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) return false;
        auto get = [&](auto& fn, const char* name) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(dll, name)); };
        get(MiniDumpWriteDump, "MiniDumpWriteDump");
        get(SymInitializeW, "SymInitializeW");
        get(SymCleanup, "SymCleanup");
        get(SymLoadModuleExW, "SymLoadModuleExW");
        get(SymSetOptions, "SymSetOptions");
        get(SymFromAddrW, "SymFromAddrW");
        get(SymGetLineFromAddrW64, "SymGetLineFromAddrW64");
        get(StackWalk64, "StackWalk64");
        get(SymFunctionTableAccess64, "SymFunctionTableAccess64");
        get(SymGetModuleBase64, "SymGetModuleBase64");
        get(UnDecorateSymbolName, "UnDecorateSymbolName");
        return MiniDumpWriteDump != nullptr;
    }

    const char* ModuleKindName(ModuleKind k)
    {
        switch (k)
        {
        case ModuleKind::Game: return "game";
        case ModuleKind::Loader: return "loader";
        case ModuleKind::Plugin: return "plugin";
        case ModuleKind::System: return "system";
        default: return "";
        }
    }

    namespace
    {
        // modules

        struct ModuleInfo
        {
            uintptr_t base;
            uintptr_t end;
            wchar_t path[MAX_PATH];
            int nameOffset; // offset, not a pointer, because the table gets sorted
            ModuleKind kind;
            mutable uintptr_t preferredBase; // image base in the file header, see PreferredBase
            mutable int preferredState;      // 0 not read yet, 1 read, 2 unavailable

            const wchar_t* Name() const { return path + nameOffset; }
        };

        constexpr int kMaxModules = 1024;
        ModuleInfo g_modules[kMaxModules];
        int g_moduleCount = 0;

        bool StartsWithI(const wchar_t* s, const wchar_t* prefix)
        {
            size_t n = wcslen(prefix);
            return n && _wcsnicmp(s, prefix, n) == 0;
        }

        bool EndsWithI(const wchar_t* s, const wchar_t* suffix)
        {
            size_t a = wcslen(s), b = wcslen(suffix);
            return a >= b && _wcsicmp(s + a - b, suffix) == 0;
        }

        ModuleKind Classify(const ModuleInfo& m, const Environment& env)
        {
            if ((HMODULE)m.base == env.loader) return ModuleKind::Loader;
            if ((HMODULE)m.base == GetModuleHandleW(nullptr)) return ModuleKind::Game;
            if (EndsWithI(m.path, L".asi")) return ModuleKind::Plugin;
            wchar_t dir[MAX_PATH * 2];
            for (const wchar_t* sub : { L"scripts\\", L"plugins\\" })
            {
                swprintf_s(dir, L"%s%s", env.loaderDir, sub);
                if (StartsWithI(m.path, dir)) return ModuleKind::Plugin;
                swprintf_s(dir, L"%s%s", env.exeDir, sub);
                if (StartsWithI(m.path, dir)) return ModuleKind::Plugin;
            }
            if (StartsWithI(m.path, env.windowsDir)) return ModuleKind::System;
            return ModuleKind::Other;
        }

        void CollectModules(const Environment& env)
        {
            g_moduleCount = 0;
            auto add = [&](uintptr_t base, size_t size, const wchar_t* path) {
                if (g_moduleCount >= kMaxModules) return;
                ModuleInfo& m = g_modules[g_moduleCount++];
                m.base = base;
                m.end = base + size;
                wcsncpy_s(m.path, path, _TRUNCATE);
                const wchar_t* slash = wcsrchr(m.path, L'\\');
                m.nameOffset = slash ? (int)(slash + 1 - m.path) : 0;
                m.kind = Classify(m, env);
                m.preferredBase = 0;
                m.preferredState = 0;
            };
            // the snapshot fails with ERROR_BAD_LENGTH while another thread loads or unloads a module
            HANDLE snap = INVALID_HANDLE_VALUE;
            for (int attempt = 0; attempt < 10 && snap == INVALID_HANDLE_VALUE; ++attempt)
            {
                snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
                if (snap == INVALID_HANDLE_VALUE && GetLastError() != ERROR_BAD_LENGTH) break;
            }
            if (snap != INVALID_HANDLE_VALUE)
            {
                MODULEENTRY32W me{ sizeof(me) };
                for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) add((uintptr_t)me.modBaseAddr, me.modBaseSize, me.szExePath);
                CloseHandle(snap);
            }
            else
            {
                static HMODULE modules[kMaxModules];
                DWORD needed = 0;
                if (K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed))
                    for (DWORD i = 0; i < needed / sizeof(HMODULE) && i < kMaxModules; ++i)
                    {
                        MODULEINFO info{};
                        wchar_t path[MAX_PATH];
                        if (K32GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof(info)) && GetModuleFileNameW(modules[i], path, MAX_PATH))
                            add((uintptr_t)info.lpBaseOfDll, info.SizeOfImage, path);
                    }
            }
            // insertion sort by base, no allocations
            for (int i = 1; i < g_moduleCount; ++i)
                for (int j = i; j > 0 && g_modules[j - 1].base > g_modules[j].base; --j)
                {
                    ModuleInfo t = g_modules[j];
                    g_modules[j] = g_modules[j - 1];
                    g_modules[j - 1] = t;
                }
        }

        const ModuleInfo* FindModule(uintptr_t addr)
        {
            for (int i = 0; i < g_moduleCount; ++i)
                if (addr >= g_modules[i].base && addr < g_modules[i].end) return &g_modules[i];
            return nullptr;
        }

        // read under __try, the module may be partly unmapped
        struct ImageInfo
        {
            DWORD timestamp = 0;
            VS_FIXEDFILEINFO version{};
            bool hasVersion = false;
            char pdb[MAX_PATH] = {};
        };

        IMAGE_NT_HEADERS* NtHeaders(uintptr_t base)
        {
            auto dos = (IMAGE_DOS_HEADER*)base;
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
            auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
            return nt->Signature == IMAGE_NT_SIGNATURE ? nt : nullptr;
        }

        // Walks the resource directory by hand. FindResource could need the loader lock, which the crashed thread may hold.
        bool ReadVersion(uintptr_t base, IMAGE_NT_HEADERS* nt, VS_FIXEDFILEINFO& out)
        {
            auto& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE];
            if (!dd.VirtualAddress) return false;
            uintptr_t root = base + dd.VirtualAddress;
            auto findId = [&](uintptr_t dir, WORD id, bool first) -> const IMAGE_RESOURCE_DIRECTORY_ENTRY* {
                auto d = (IMAGE_RESOURCE_DIRECTORY*)dir;
                auto e = (IMAGE_RESOURCE_DIRECTORY_ENTRY*)(d + 1);
                int n = d->NumberOfNamedEntries + d->NumberOfIdEntries;
                for (int i = 0; i < n; ++i)
                    if (first || (!e[i].NameIsString && e[i].Id == id)) return &e[i];
                return nullptr;
            };
            auto type = findId(root, 16 /* RT_VERSION */, false);
            if (!type || !type->DataIsDirectory) return false;
            auto name = findId(root + type->OffsetToDirectory, 0, true);
            if (!name || !name->DataIsDirectory) return false;
            auto lang = findId(root + name->OffsetToDirectory, 0, true);
            if (!lang || lang->DataIsDirectory) return false;
            auto data = (IMAGE_RESOURCE_DATA_ENTRY*)(root + lang->OffsetToData);
            auto p = (const BYTE*)(base + data->OffsetToData);
            for (DWORD i = 0; i + sizeof(VS_FIXEDFILEINFO) <= data->Size && i < 256; i += 4)
                if (*(const DWORD*)(p + i) == 0xFEEF04BD)
                {
                    memcpy(&out, p + i, sizeof(out));
                    return true;
                }
            return false;
        }

        void ReadPdbName(uintptr_t base, IMAGE_NT_HEADERS* nt, char* out, size_t cap)
        {
            auto& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
            if (!dd.VirtualAddress) return;
            auto dbg = (IMAGE_DEBUG_DIRECTORY*)(base + dd.VirtualAddress);
            for (DWORD i = 0; i < dd.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i)
            {
                if (dbg[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || !dbg[i].AddressOfRawData) continue;
                auto cv = (const char*)(base + dbg[i].AddressOfRawData);
                if (memcmp(cv, "RSDS", 4) != 0) continue;
                const char* name = cv + 24;
                const char* slash = strrchr(name, '\\');
                strncpy_s(out, cap, slash ? slash + 1 : name, _TRUNCATE);
                return;
            }
        }

        bool ReadImageInfo(uintptr_t base, ImageInfo& info)
        {
            __try
            {
                auto nt = NtHeaders(base);
                if (!nt) return false;
                info.timestamp = nt->FileHeader.TimeDateStamp;
                info.hasVersion = ReadVersion(base, nt, info.version);
                ReadPdbName(base, nt, info.pdb, sizeof(info.pdb));
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        void WriteVersion(Writer& w, const ImageInfo& ii)
        {
            if (!ii.hasVersion)
            {
                w.Raw("-");
                return;
            }
            w.Printf("%u.%u.%u.%u", HIWORD(ii.version.dwFileVersionMS), LOWORD(ii.version.dwFileVersionMS), HIWORD(ii.version.dwFileVersionLS),
                     LOWORD(ii.version.dwFileVersionLS));
        }

        // The current time, read from the page Windows maps into every process instead of through GetSystemTimeAsFileTime:
        // plugins hook that function to start up, and a crash inside such a hook leaves its lock held, which would stop
        // the report here.
        ULONGLONG SystemTimeNow()
        {
            struct KSystemTime
            {
                ULONG low;
                LONG high1;
                LONG high2;
            };
            auto t = (const volatile KSystemTime*)0x7FFE0014; // KUSER_SHARED_DATA.SystemTime
            LONG high;
            ULONG low;
            do
            {
                high = t->high1;
                low = t->low;
            } while (high != t->high2);
            return ((ULONGLONG)(ULONG)high << 32) | low;
        }

        // Reproducible builds (all current system DLLs) store a hash here, so only plausible values are shown as a date.
        void WriteBuildDate(Writer& w, DWORD t)
        {
            __time64_t tt = t, now = (__time64_t)(SystemTimeNow() / 10000000ULL - 11644473600ULL);
            struct tm tmv;
            if (t && tt <= now + 86400 && _gmtime64_s(&tmv, &tt) == 0 && tmv.tm_year >= 95)
                w.Printf("built %04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
            else
                w.Printf("timestamp %08lX", t);
        }

        // symbols

        HANDLE g_symProcess = nullptr;
        bool g_symbols = false;
        bool g_insideLoader = false; // CrashInfo::insideLoader

        void InitSymbols(const Environment& env)
        {
            // SymInitialize loads DLLs (delay loads in dbghelp and rpcrt4), which waits for the crashed thread
            if (!env.dbghelp.SymInitializeW || g_insideLoader) return;
            // a separate process handle gives us our own DbgHelp session even if the game uses DbgHelp
            if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &g_symProcess, 0, FALSE, DUPLICATE_SAME_ACCESS))
                g_symProcess = GetCurrentProcess();
            if (env.dbghelp.SymSetOptions)
                env.dbghelp.SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                                          SYMOPT_INCLUDE_32BIT_MODULES);
            wchar_t search[MAX_PATH * 5];
            swprintf_s(search, L"%s;%s;%sscripts;%splugins", env.exeDir, env.loaderDir, env.loaderDir, env.loaderDir);
            g_symbols = env.dbghelp.SymInitializeW(g_symProcess, search, TRUE) != FALSE;
            if (g_symbols || !env.dbghelp.SymLoadModuleExW) return;
            // enumeration can fail while another thread loads or unloads a module, so register them from our table
            if (env.dbghelp.SymCleanup) env.dbghelp.SymCleanup(g_symProcess);
            g_symbols = env.dbghelp.SymInitializeW(g_symProcess, search, FALSE) != FALSE;
            if (!g_symbols) return;
            for (int i = 0; i < g_moduleCount; ++i)
            {
                const auto& m = g_modules[i];
                env.dbghelp.SymLoadModuleExW(g_symProcess, nullptr, m.path, nullptr, m.base, (DWORD)(m.end - m.base), nullptr, 0);
            }
        }

        void CleanupSymbols(const Environment& env)
        {
            if (g_symbols && env.dbghelp.SymCleanup) env.dbghelp.SymCleanup(g_symProcess);
            if (g_symProcess && g_symProcess != GetCurrentProcess()) CloseHandle(g_symProcess);
            g_symProcess = nullptr;
            g_symbols = false;
        }

        bool SymbolName(const Environment& env, uintptr_t addr, wchar_t* out, size_t cap)
        {
            if (!g_symbols || !env.dbghelp.SymFromAddrW) return false;
            alignas(8) char buffer[sizeof(SYMBOL_INFOW) + 256 * sizeof(wchar_t)];
            auto sym = (SYMBOL_INFOW*)buffer;
            memset(sym, 0, sizeof(SYMBOL_INFOW));
            sym->SizeOfStruct = sizeof(SYMBOL_INFOW);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (!env.dbghelp.SymFromAddrW(g_symProcess, addr, &disp, sym)) return false;
            wcsncpy_s(out, cap, sym->Name, _TRUNCATE);
            return true;
        }

        // code outside any module, e.g. .cxx snippets
        bool DescribeCode(uintptr_t addr, char* out, size_t size)
        {
            auto describe = g_codeDescriber;
            if (!describe) return false;
            __try
            {
                return describe((const void*)addr, out, size);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        // A module that was loaded there before, from the loader's list of the last unloads (names cut to 31 characters).
        struct UnloadedModule
        {
            uintptr_t base = 0;
            wchar_t name[33] = {};
        };

        bool FindUnloaded(uintptr_t addr, UnloadedModule& out)
        {
            using RtlGetUnloadEventTraceExFn = void(NTAPI*)(PULONG * elementSize, PULONG * elementCount, PVOID * eventTrace);
            auto get = (RtlGetUnloadEventTraceExFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetUnloadEventTraceEx");
            if (!get) return false;
            struct Event
            {
                PVOID base;
                SIZE_T size;
                ULONG sequence;
                ULONG timeDateStamp;
                ULONG checkSum;
                WCHAR name[32];
            };
            __try
            {
                PULONG elementSize = nullptr, elementCount = nullptr;
                PVOID trace = nullptr;
                get(&elementSize, &elementCount, &trace);
                if (!elementSize || !elementCount || !trace || *elementSize < sizeof(Event)) return false;
                auto events = *(const BYTE* const*)trace;
                const Event* best = nullptr;
                for (ULONG i = 0; events && i < *elementCount && i < 1024; ++i)
                {
                    auto e = (const Event*)(events + (size_t)i * *elementSize);
                    if (e->base && addr >= (uintptr_t)e->base && addr - (uintptr_t)e->base < e->size && (!best || e->sequence > best->sequence)) best = e;
                }
                if (!best) return false;
                out.base = (uintptr_t)best->base;
                wcsncpy_s(out.name, best->name, 32);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        // "module+0x1234 (Function+0x12) [file.cpp:42]"
        void WriteLocation(Writer& w, const Environment& env, uintptr_t addr, bool symbols = true)
        {
            const ModuleInfo* m = FindModule(addr);
            if (m) w.Printf("%ls+0x%IX", m->Name(), (size_t)(addr - m->base));
            else
            {
                char text[512];
                if (DescribeCode(addr, text, sizeof(text)))
                {
                    w.Raw("snippet ");
                    w.Raw(text);
                    return;
                }
                UnloadedModule u;
                if (FindUnloaded(addr, u))
                {
                    w.Printf("%ls+0x%IX (unloaded module)", u.name, (size_t)(addr - u.base));
                    return;
                }
                w.Raw("<unknown module>");
            }
            if (!symbols || !g_symbols || !env.dbghelp.SymFromAddrW) return;
            alignas(8) static char symBuffer[sizeof(SYMBOL_INFOW) + 512 * sizeof(wchar_t)];
            auto sym = (SYMBOL_INFOW*)symBuffer;
            memset(sym, 0, sizeof(SYMBOL_INFOW));
            sym->SizeOfStruct = sizeof(SYMBOL_INFOW);
            sym->MaxNameLen = 511;
            DWORD64 disp = 0;
            if (env.dbghelp.SymFromAddrW(g_symProcess, addr, &disp, sym))
            {
                w.Raw(" (");
                constexpr int kMaxName = 120;
                int nameLen = (int)wcslen(sym->Name);
                w.Wide(sym->Name, nameLen > kMaxName ? kMaxName : nameLen);
                if (nameLen > kMaxName) w.Raw("...");
                w.Printf("+0x%llX)", (unsigned long long)disp);
                IMAGEHLP_LINEW64 line{ sizeof(line) };
                DWORD ldisp = 0;
                if (env.dbghelp.SymGetLineFromAddrW64 && env.dbghelp.SymGetLineFromAddrW64(g_symProcess, addr, &ldisp, &line) && line.FileName)
                {
                    const wchar_t* file = wcsrchr(line.FileName, L'\\');
                    w.Raw(" [");
                    w.Wide(file ? file + 1 : line.FileName);
                    w.Printf(":%lu]", line.LineNumber);
                }
            }
        }

        // exception decoding

        struct CodeName
        {
            DWORD code;
            const char* name;
            const char* text;
        };

        const CodeName kCodes[] = {
            { 0xC0000005, "EXCEPTION_ACCESS_VIOLATION", "access violation" },
            { 0xC0000006, "EXCEPTION_IN_PAGE_ERROR", "the page could not be read from disk (file or drive gone?)" },
            { 0xC00000FD, "EXCEPTION_STACK_OVERFLOW", "the thread ran out of stack" },
            { 0xC0000094, "EXCEPTION_INT_DIVIDE_BY_ZERO", "integer division by zero" },
            { 0xC0000095, "EXCEPTION_INT_OVERFLOW", "integer overflow" },
            { 0xC000001D, "EXCEPTION_ILLEGAL_INSTRUCTION", "illegal instruction (corrupt code or unsupported CPU feature)" },
            { 0xC0000096, "EXCEPTION_PRIV_INSTRUCTION", "privileged instruction" },
            { 0xC0000025, "EXCEPTION_NONCONTINUABLE_EXCEPTION", "execution continued after a non-continuable exception" },
            { 0xC0000026, "EXCEPTION_INVALID_DISPOSITION", "invalid exception disposition" },
            { 0xC000008C, "EXCEPTION_ARRAY_BOUNDS_EXCEEDED", "array bounds exceeded" },
            { 0xC000008D, "EXCEPTION_FLT_DENORMAL_OPERAND", "floating point: denormal operand" },
            { 0xC000008E, "EXCEPTION_FLT_DIVIDE_BY_ZERO", "floating point: division by zero" },
            { 0xC000008F, "EXCEPTION_FLT_INEXACT_RESULT", "floating point: inexact result" },
            { 0xC0000090, "EXCEPTION_FLT_INVALID_OPERATION", "floating point: invalid operation" },
            { 0xC0000091, "EXCEPTION_FLT_OVERFLOW", "floating point: overflow" },
            { 0xC0000092, "EXCEPTION_FLT_STACK_CHECK", "floating point: stack check" },
            { 0xC0000093, "EXCEPTION_FLT_UNDERFLOW", "floating point: underflow" },
            { 0xC00002B4, "STATUS_FLOAT_MULTIPLE_FAULTS", "floating point: multiple faults" },
            { 0xC00002B5, "STATUS_FLOAT_MULTIPLE_TRAPS", "floating point: multiple traps" },
            { 0x80000003, "EXCEPTION_BREAKPOINT", "breakpoint (int 3) without a debugger" },
            { 0x80000004, "EXCEPTION_SINGLE_STEP", "single step without a debugger" },
            { 0x80000001, "EXCEPTION_GUARD_PAGE", "guard page accessed" },
            { 0xC0000008, "EXCEPTION_INVALID_HANDLE", "invalid handle" },
            { 0xC0000374, "STATUS_HEAP_CORRUPTION", "heap corruption" },
            { 0xC0000409, "STATUS_STACK_BUFFER_OVERRUN", "stack buffer overrun or fail-fast" },
            { 0xC0000417, "STATUS_INVALID_CRUNTIME_PARAMETER", "invalid parameter passed to a C runtime function" },
            { 0xC0000420, "STATUS_ASSERTION_FAILURE", "assertion failure" },
            { 0xC0000135, "STATUS_DLL_NOT_FOUND", "a required DLL was not found" },
            { 0xC0000139, "STATUS_ENTRYPOINT_NOT_FOUND", "a required DLL export was not found" },
            { 0xC0000142, "STATUS_DLL_INIT_FAILED", "a DLL failed to initialize" },
            { 0xC000041D, "STATUS_FATAL_USER_CALLBACK_EXCEPTION", "an exception in a window procedure / callback" },
            { 0xE06D7363, "C++ exception", "unhandled C++ exception" },
            { 0xE0434352, "CLR exception", "unhandled .NET exception" },
            { 0x0EEDFADE, "Delphi exception", "unhandled Delphi exception" },
            { 0x40010005, "DBG_CONTROL_C", "Ctrl+C" },
            { 0x406D1388, "MS_VC_EXCEPTION", "thread naming exception" },
        };

        const CodeName* FindCode(DWORD code)
        {
            for (auto& c : kCodes)
                if (c.code == code) return &c;
            return nullptr;
        }

        const char* FastFailName(ULONG_PTR code)
        {
            switch (code)
            {
            case 2: return "FAST_FAIL_STACK_COOKIE_CHECK_FAILURE (stack buffer overrun)";
            case 3: return "FAST_FAIL_CORRUPT_LIST_ENTRY";
            case 5: return "FAST_FAIL_INVALID_ARG";
            case 7: return "FAST_FAIL_FATAL_APP_EXIT (abort)";
            case 10: return "FAST_FAIL_INVALID_SET_OF_CONTEXT";
            case 13: return "FAST_FAIL_GUARD_ICALL_CHECK_FAILURE (control flow guard)";
            case 14: return "FAST_FAIL_INVALID_IAT";
            case 15: return "FAST_FAIL_RANGE_CHECK_FAILURE";
            case 23: return "FAST_FAIL_INVALID_FILE_OPERATION";
            default: return nullptr;
            }
        }

        // MSVC C++ exception: thrown type name and std::exception::what()
        bool DecodeCppException(const EXCEPTION_RECORD* er, const Environment& env, char* type, size_t typeCap, char* what, size_t whatCap)
        {
            type[0] = what[0] = '\0';
            if (er->ExceptionCode != 0xE06D7363 || er->NumberParameters < 3) return false;
            __try
            {
                uintptr_t object = er->ExceptionInformation[1];
                uintptr_t throwInfo = er->ExceptionInformation[2];
#ifdef _WIN64
                uintptr_t imageBase = er->NumberParameters >= 4 ? er->ExceptionInformation[3] : 0;
#else
                uintptr_t imageBase = 0;
#endif
                if (!throwInfo) return false; // "throw;" with no active exception
                // ThrowInfo { attributes, pmfnUnwind, pForwardCompat, pCatchableTypeArray } (RVAs on x64)
                uintptr_t cta = imageBase + (uintptr_t)(uint32_t)((const int*)throwInfo)[3];
                int count = *(const int*)cta;
                uintptr_t stdException = 0;
                for (int i = 0; i < count && i < 64; ++i)
                {
                    // CatchableType { properties, pType, PMD { mdisp, pdisp, vdisp }, sizeOrOffset, copyFunction }
                    auto ct = (const int*)(imageBase + (uintptr_t)(uint32_t)((const int*)(cta + 4))[i]);
                    uintptr_t td = imageBase + (uintptr_t)(uint32_t)ct[1];
                    const char* name = (const char*)(td + 2 * sizeof(void*)); // TypeDescriptor { vftable, spare, name[] }
                    if (i == 0)
                    {
                        char und[256];
                        if (name[0] == '.' && env.dbghelp.UnDecorateSymbolName &&
                            env.dbghelp.UnDecorateSymbolName(name + 1, und, sizeof(und), UNDNAME_NO_ARGUMENTS | UNDNAME_32_BIT_DECODE))
                        {
                            const char* t = und;
                            if (!strncmp(t, "class ", 6)) t += 6;
                            else if (!strncmp(t, "struct ", 7)) t += 7;
                            strncpy_s(type, typeCap, t, _TRUNCATE);
                        }
                        else
                            strncpy_s(type, typeCap, name, _TRUNCATE);
                    }
                    if (strcmp(name, ".?AVexception@std@@") == 0 && ct[3] == -1 /* pdisp: no virtual base */)
                        stdException = object + ct[2];
                }
                if (stdException)
                {
                    void** vtable = *(void***)stdException;
#ifdef _WIN64
                    using WhatFn = const char* (*)(void*);
#else
                    using WhatFn = const char*(__thiscall*)(void*);
#endif
                    const char* msg = ((WhatFn)vtable[1])((void*)stdException);
                    if (msg) strncpy_s(what, whatCap, msg, _TRUNCATE);
                }
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return type[0] != '\0';
            }
        }

        void WriteExceptionText(Writer& w, const EXCEPTION_RECORD* er, const Environment& env)
        {
            const CodeName* c = FindCode(er->ExceptionCode);
            w.Printf("%s (0x%08X)", c ? c->name : "unknown exception", er->ExceptionCode);
            if ((er->ExceptionCode == 0xC0000005 || er->ExceptionCode == 0xC0000006) && er->NumberParameters >= 2)
            {
                ULONG_PTR op = er->ExceptionInformation[0];
                uintptr_t at = er->ExceptionInformation[1];
                w.Printf(": %s address " CRASH_PTR, op == 0 ? "reading" : op == 1 ? "writing" : op == 8 ? "executing (DEP) at" : "accessing", at);
                if (at < 0x10000) w.Raw(" (null pointer)");
                else if (const ModuleInfo* m = FindModule(at)) w.Printf(" (%ls+0x%IX)", m->Name(), (size_t)(at - m->base));
                else if (UnloadedModule u; FindUnloaded(at, u)) w.Printf(" (%ls+0x%IX, unloaded module)", u.name, (size_t)(at - u.base));
                if (er->ExceptionCode == 0xC0000006 && er->NumberParameters >= 3) w.Printf(", NTSTATUS 0x%08IX", (size_t)er->ExceptionInformation[2]);
            }
            else if (er->ExceptionCode == 0xE06D7363)
            {
                char type[256], what[512];
                if (DecodeCppException(er, env, type, sizeof(type), what, sizeof(what)))
                {
                    w.Printf(": %s", type[0] ? type : "unknown type");
                    if (what[0]) w.Printf(": \"%s\"", what);
                }
                else
                    w.Raw(" (rethrow or unknown type)");
            }
            else if (er->ExceptionCode == 0xC0000409 && er->NumberParameters >= 1)
            {
                const char* ff = FastFailName(er->ExceptionInformation[0]);
                if (ff) w.Printf(": %s", ff);
                else w.Printf(": fail-fast code %Iu", (size_t)er->ExceptionInformation[0]);
            }
            else if (c)
                w.Printf(": %s", c->text);
            else if (!g_insideLoader) // FormatMessage can load a MUI file
            {
                // let ntdll describe unknown NTSTATUS codes
                char msg[256] = {};
                if (FormatMessageA(FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK, GetModuleHandleW(L"ntdll.dll"),
                                   er->ExceptionCode, 0, msg, sizeof(msg), nullptr))
                {
                    size_t n = strlen(msg);
                    while (n && (msg[n - 1] == ' ' || msg[n - 1] == '\r' || msg[n - 1] == '\n')) msg[--n] = '\0';
                    w.Printf(": %s", msg);
                }
            }
        }

        // stack walking

        constexpr int kMaxFrames = 64;
        uintptr_t g_frames[kMaxFrames];
        int g_frameCount = 0;

        uintptr_t StackTop(uintptr_t sp);

        // Without dbghelp: unwind data on x64, the frame pointer chain on x86. Needs nothing but ntdll.
        void WalkStackNative(const CONTEXT* ctx)
        {
            __try
            {
#ifdef _WIN64
                CONTEXT c = *ctx;
                while (g_frameCount < kMaxFrames && c.Rip)
                {
                    g_frames[g_frameCount++] = (uintptr_t)c.Rip;
                    DWORD64 sp = c.Rsp, base = 0;
                    if (auto fe = RtlLookupFunctionEntry(c.Rip, &base, nullptr))
                    {
                        PVOID handlerData = nullptr;
                        DWORD64 establisher = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fe, &c, &handlerData, &establisher, nullptr);
                    }
                    else // leaf function
                    {
                        c.Rip = *(const DWORD64*)c.Rsp;
                        c.Rsp += 8;
                    }
                    if (c.Rsp <= sp) break;
                }
#else
                uintptr_t top = StackTop(ctx->Esp), fp = ctx->Ebp;
                g_frames[g_frameCount++] = ctx->Eip;
                while (g_frameCount < kMaxFrames && fp >= ctx->Esp && fp + 8 <= top && !(fp & 3))
                {
                    uintptr_t ret = ((const uintptr_t*)fp)[1], next = ((const uintptr_t*)fp)[0];
                    if (!ret) break;
                    g_frames[g_frameCount++] = ret;
                    if (next <= fp) break;
                    fp = next;
                }
#endif
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }

        void WalkStack(const Environment& env, const CONTEXT* ctx)
        {
            g_frameCount = 0;
            if (!env.dbghelp.CanWalk() || !g_symbols)
            {
                WalkStackNative(ctx);
                if (!g_frameCount)
                {
#ifdef _WIN64
                    g_frames[g_frameCount++] = ctx->Rip;
#else
                    g_frames[g_frameCount++] = ctx->Eip;
#endif
                }
                return;
            }
            CONTEXT c = *ctx; // StackWalk64 modifies it
            STACKFRAME64 sf{};
#ifdef _WIN64
            DWORD machine = IMAGE_FILE_MACHINE_AMD64;
            sf.AddrPC.Offset = c.Rip;
            sf.AddrFrame.Offset = c.Rbp;
            sf.AddrStack.Offset = c.Rsp;
#else
            DWORD machine = IMAGE_FILE_MACHINE_I386;
            sf.AddrPC.Offset = c.Eip;
            sf.AddrFrame.Offset = c.Ebp;
            sf.AddrStack.Offset = c.Esp;
#endif
            sf.AddrPC.Mode = sf.AddrFrame.Mode = sf.AddrStack.Mode = AddrModeFlat;
            DWORD64 lastSp = 0;
            while (g_frameCount < kMaxFrames)
            {
                if (!env.dbghelp.StackWalk64(machine, g_symProcess, GetCurrentThread(), &sf, &c, nullptr, env.dbghelp.SymFunctionTableAccess64,
                                             env.dbghelp.SymGetModuleBase64, nullptr))
                    break;
                if (!sf.AddrPC.Offset) break;
                if (g_frameCount && sf.AddrStack.Offset == lastSp && (uintptr_t)sf.AddrPC.Offset == g_frames[g_frameCount - 1]) break; // no progress
                lastSp = sf.AddrStack.Offset;
                g_frames[g_frameCount++] = (uintptr_t)sf.AddrPC.Offset;
            }
            if (!g_frameCount)
            {
#ifdef _WIN64
                g_frames[g_frameCount++] = ctx->Rip;
#else
                g_frames[g_frameCount++] = ctx->Eip;
#endif
            }
        }

        bool IsExecutable(uintptr_t addr)
        {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery((void*)addr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
            return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
        }

        // instruction before addr looks like a call (E8 rel32 or FF /2)
        bool AfterCall(uintptr_t addr)
        {
            __try
            {
                auto p = (const BYTE*)addr;
                if (p[-5] == 0xE8) return true;
                for (int k = 2; k <= 7; ++k)
                    if (p[-k] == 0xFF && (p[-k + 1] & 0x38) == 0x10) return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
            return false;
        }

        uintptr_t StackTop(uintptr_t sp)
        {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery((void*)sp, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return sp;
            return (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        }

        bool ReadPtr(uintptr_t addr, uintptr_t& out)
        {
            __try
            {
                out = *(const uintptr_t*)addr;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool ReadByte(uintptr_t addr, BYTE& out)
        {
            __try
            {
                out = *(const BYTE*)addr;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        // Addresses as a disassembler shows them. The module file on disk is what IDA loads: the image base from
        // its header (the loader rewrites the one in memory after relocating) and the original, unpatched code.

        struct PeLayout
        {
            ULONGLONG imageBase = 0;
            const IMAGE_SECTION_HEADER* sections = nullptr;
            int sectionCount = 0;
            DWORD relocRva = 0, relocSize = 0;
        };

        // bounds checked; sections only when they fit in the buffer
        bool ParsePe(const BYTE* p, size_t size, PeLayout& out)
        {
            out = {};
            if (size < sizeof(IMAGE_DOS_HEADER)) return false;
            auto dos = (const IMAGE_DOS_HEADER*)p;
            if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || (size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS32) > size) return false;
            auto nt = (const IMAGE_NT_HEADERS32*)(p + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
            const IMAGE_DATA_DIRECTORY* dirs;
            DWORD ndirs;
            if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC)
            {
                out.imageBase = nt->OptionalHeader.ImageBase;
                dirs = nt->OptionalHeader.DataDirectory;
                ndirs = nt->OptionalHeader.NumberOfRvaAndSizes;
            }
            else if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC && (size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) <= size)
            {
                auto nt64 = (const IMAGE_NT_HEADERS64*)nt;
                out.imageBase = nt64->OptionalHeader.ImageBase;
                dirs = nt64->OptionalHeader.DataDirectory;
                ndirs = nt64->OptionalHeader.NumberOfRvaAndSizes;
            }
            else
                return false;
            if (ndirs > IMAGE_DIRECTORY_ENTRY_BASERELOC && (const BYTE*)&dirs[IMAGE_DIRECTORY_ENTRY_BASERELOC + 1] <= p + size)
            {
                out.relocRva = dirs[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress;
                out.relocSize = dirs[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size;
            }
            auto sec = (const IMAGE_SECTION_HEADER*)((const BYTE*)&nt->OptionalHeader + nt->FileHeader.SizeOfOptionalHeader);
            int n = nt->FileHeader.NumberOfSections;
            if ((const BYTE*)sec >= p && (const BYTE*)(sec + n) <= p + size)
            {
                out.sections = sec;
                out.sectionCount = n;
            }
            return true;
        }

        // the module file mapped read-only, one at a time
        struct ImageFile
        {
            const ModuleInfo* module = nullptr;
            HANDLE file = INVALID_HANDLE_VALUE;
            HANDLE mapping = nullptr;
            const BYTE* view = nullptr;
            size_t size = 0;
            PeLayout pe;
        } g_image;

        void CloseImage()
        {
            if (g_image.view) UnmapViewOfFile(g_image.view);
            if (g_image.mapping) CloseHandle(g_image.mapping);
            if (g_image.file != INVALID_HANDLE_VALUE) CloseHandle(g_image.file);
            g_image = {};
        }

        bool ParseMapped()
        {
            __try
            {
                return ParsePe(g_image.view, g_image.size, g_image.pe) && g_image.pe.sectionCount;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool OpenImage(const ModuleInfo* m)
        {
            if (g_image.module == m) return g_image.view != nullptr;
            CloseImage();
            g_image.module = m;
            g_image.file = CreateFileW(m->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER size{};
            if (g_image.file == INVALID_HANDLE_VALUE || !GetFileSizeEx(g_image.file, &size) || size.QuadPart <= 0 || size.QuadPart > (1ll << 30)) return false;
            g_image.mapping = CreateFileMappingW(g_image.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
            if (g_image.mapping) g_image.view = (const BYTE*)MapViewOfFile(g_image.mapping, FILE_MAP_READ, 0, 0, 0);
            if (!g_image.view) return false;
            g_image.size = (size_t)size.QuadPart;
            if (ParseMapped()) return true;
            UnmapViewOfFile(g_image.view);
            g_image.view = nullptr;
            return false;
        }

        // the image base IDA uses for the module; 0 if the file can't be read
        uintptr_t PreferredBase(const ModuleInfo* m)
        {
            if (m->preferredState) return m->preferredState == 1 ? m->preferredBase : 0;
            m->preferredState = 2;
            if (g_image.module == m && g_image.view)
            {
                m->preferredBase = (uintptr_t)g_image.pe.imageBase;
                m->preferredState = 1;
                return m->preferredBase;
            }
            static BYTE header[4096];
            HANDLE f = CreateFileW(m->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (f == INVALID_HANDLE_VALUE) return 0;
            DWORD got = 0;
            BOOL ok = ReadFile(f, header, sizeof(header), &got, nullptr);
            CloseHandle(f);
            PeLayout pe;
            if (!ok || !ParsePe(header, got, pe) || !pe.imageBase || pe.imageBase > (ULONGLONG)UINTPTR_MAX) return 0;
            m->preferredBase = (uintptr_t)pe.imageBase;
            m->preferredState = 1;
            return m->preferredBase;
        }

        // the address in IDA for code in a module
        bool IdaAddress(uintptr_t addr, uintptr_t& out)
        {
            const ModuleInfo* m = FindModule(addr);
            uintptr_t base = m ? PreferredBase(m) : 0;
            if (!base) return false;
            out = base + (addr - m->base);
            return true;
        }

        void WriteIda(Writer& w, uintptr_t addr, const char* prefix = "  IDA ")
        {
            uintptr_t ida;
            if (IdaAddress(addr, ida)) w.Printf("%s" CRASH_PTR, prefix, ida);
        }

        // byte patterns

        constexpr int kPatternMax = 64;
        constexpr int kPatternMin = 8;

        struct Pattern
        {
            BYTE bytes[kPatternMax];
            bool wild[kPatternMax];
            int len = 0;
            int lead = 0;       // bytes before the address
            int occurrence = 0; // 0: unique; otherwise the address is match number <occurrence> of <matches>, in address order
            int matches = 0;
            bool patched = false; // the code in memory differs from the file
        };

        DWORD RawSpan(const IMAGE_SECTION_HEADER& s)
        {
            DWORD raw = s.SizeOfRawData;
            return s.Misc.VirtualSize && s.Misc.VirtualSize < raw ? s.Misc.VirtualSize : raw;
        }

        int SectionOf(DWORD rva)
        {
            for (int i = 0; i < g_image.pe.sectionCount; ++i)
            {
                const auto& s = g_image.pe.sections[i];
                if (rva >= s.VirtualAddress && rva - s.VirtualAddress < RawSpan(s)) return i;
            }
            return -1;
        }

        bool RvaToOffset(DWORD rva, DWORD len, size_t& off)
        {
            int i = SectionOf(rva);
            if (i < 0) return false;
            const auto& s = g_image.pe.sections[i];
            off = (size_t)s.PointerToRawData + (rva - s.VirtualAddress);
            return rva - s.VirtualAddress + (ULONGLONG)len <= s.SizeOfRawData && off + len <= g_image.size;
        }

        // Bytes that differ between the file and memory or between game versions: fixups the loader relocates,
        // and the displacements of near calls and jumps that land in the module's code.
        void MarkWildcards(DWORD start, int len, bool* wild, const BYTE* bytes)
        {
            const PeLayout& pe = g_image.pe;
            size_t off;
            if (pe.relocRva && pe.relocSize && RvaToOffset(pe.relocRva, pe.relocSize, off))
            {
                const BYTE* p = g_image.view + off;
                const BYTE* end = p + pe.relocSize;
                while (p + sizeof(IMAGE_BASE_RELOCATION) <= end)
                {
                    auto b = (const IMAGE_BASE_RELOCATION*)p;
                    if (b->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION) || b->SizeOfBlock > (size_t)(end - p)) break;
                    DWORD page = b->VirtualAddress;
                    if ((ULONGLONG)page + 0x1008 > start && page < (ULONGLONG)start + len)
                    {
                        auto e = (const WORD*)(p + sizeof(IMAGE_BASE_RELOCATION));
                        DWORD n = (b->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / 2;
                        for (DWORD i = 0; i < n; ++i)
                        {
                            int type = e[i] >> 12, size = type == IMAGE_REL_BASED_HIGHLOW ? 4 : type == IMAGE_REL_BASED_DIR64 ? 8 : 0;
                            DWORD at = page + (e[i] & 0xFFF);
                            for (int k = 0; k < size; ++k)
                                if (at + k >= start && at + k < start + (DWORD)len) wild[at + k - start] = true;
                        }
                    }
                    p += b->SizeOfBlock;
                }
            }
            // E8/E9 rel32 and 0F 8x rel32 whose target is executable code of this module. A guess without a
            // disassembler: extra wildcards only make the pattern longer, and uniqueness is checked with them.
            for (int i = 0; i < len; ++i)
            {
                int disp = -1;
                if (bytes[i] == 0xE8 || bytes[i] == 0xE9) disp = i + 1;
                else if (bytes[i] == 0x0F && i + 1 < len && (bytes[i + 1] & 0xF0) == 0x80) disp = i + 2;
                if (disp < 0 || disp + 4 > len || wild[i]) continue;
                int32_t rel;
                memcpy(&rel, bytes + disp, 4);
                LONGLONG target = (LONGLONG)start + disp + 4 + rel;
                int s = target >= 0 && target <= 0xFFFFFFFFll ? SectionOf((DWORD)target) : -1;
                if (s < 0 || !(g_image.pe.sections[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
                for (int k = 0; k < 4; ++k) wild[disp + k] = true;
                i = disp + 3;
            }
        }

        // Longest prefix of the pattern (wildcards match anything) found anywhere else in the file's sections.
        int LongestOtherMatch(const BYTE* pat, const bool* wild, int len, size_t self)
        {
            int best = 0;
            const BYTE* v = g_image.view;
            for (int i = 0; i < g_image.pe.sectionCount; ++i)
            {
                const auto& s = g_image.pe.sections[i];
                size_t a = s.PointerToRawData, b = a + s.SizeOfRawData;
                if (b > g_image.size) b = g_image.size;
                for (size_t p = a; p < b; ++p)
                {
                    if (!wild[0])
                    {
                        auto q = (const BYTE*)memchr(v + p, pat[0], b - p);
                        if (!q) break;
                        p = q - v;
                    }
                    if (p == self) continue;
                    int lim = b - p < (size_t)len ? (int)(b - p) : len, k = 0;
                    while (k < lim && (wild[k] || v[p + k] == pat[k])) ++k;
                    if (k > best && (best = k) >= len) return best;
                }
            }
            return best;
        }

        // Matches of the whole pattern, and how many come before the address (IDA and pattern scanners go in address order).
        void CountMatches(const BYTE* pat, const bool* wild, int len, DWORD selfRva, int& before, int& total)
        {
            before = total = 0;
            const BYTE* v = g_image.view;
            for (int i = 0; i < g_image.pe.sectionCount; ++i)
            {
                const auto& s = g_image.pe.sections[i];
                size_t a = s.PointerToRawData, b = a + s.SizeOfRawData;
                if (b > g_image.size) b = g_image.size;
                for (size_t p = a; p + len <= b; ++p)
                {
                    int k = 0;
                    while (k < len && (wild[k] || v[p + k] == pat[k])) ++k;
                    if (k < len) continue;
                    ++total;
                    if (s.VirtualAddress + (p - a) < selfRva) ++before;
                }
            }
        }

        bool BuildPattern(const ModuleInfo* m, uintptr_t addr, Pattern& out)
        {
            if (!OpenImage(m)) return false;
            DWORD rva = (DWORD)(addr - m->base);
            int si = SectionOf(rva);
            if (si < 0) return false;
            const auto& s = g_image.pe.sections[si];
            DWORD secEnd = s.VirtualAddress + RawSpan(s);
            for (int lead : { 0, 16, 32, 48 })
            {
                if (rva - s.VirtualAddress < (DWORD)lead) break;
                DWORD start = rva - lead;
                int avail = secEnd - start < (DWORD)kPatternMax ? (int)(secEnd - start) : kPatternMax;
                size_t off = s.PointerToRawData + (start - s.VirtualAddress);
                if (avail <= lead || off + avail > g_image.size) break;
                memcpy(out.bytes, g_image.view + off, avail);
                memset(out.wild, 0, sizeof(out.wild));
                MarkWildcards(start, avail, out.wild, out.bytes);
                int longest = LongestOtherMatch(out.bytes, out.wild, avail, off);
                if (longest >= avail) continue; // not unique, start earlier
                int len = longest + 1;
                if (len < kPatternMin) len = avail < kPatternMin ? avail : kPatternMin;
                if (len <= lead) len = lead + 1;
                while (len < avail && out.wild[len - 1]) ++len;
                out.len = len;
                out.lead = lead;
                out.occurrence = out.matches = 0;
                break;
            }
            if (!out.len)
            {
                // not unique within kPatternMax bytes from any start: the longest one from the address, with its index
                int avail = secEnd - rva < (DWORD)kPatternMax ? (int)(secEnd - rva) : kPatternMax;
                size_t off = s.PointerToRawData + (rva - s.VirtualAddress);
                if (avail <= 0 || off + avail > g_image.size) return false;
                memcpy(out.bytes, g_image.view + off, avail);
                memset(out.wild, 0, sizeof(out.wild));
                MarkWildcards(rva, avail, out.wild, out.bytes);
                while (avail > 1 && out.wild[avail - 1]) --avail;
                int before;
                CountMatches(out.bytes, out.wild, avail, rva, before, out.matches);
                out.len = avail;
                out.lead = 0;
                out.occurrence = before + 1;
            }
            for (int k = 0; k < out.len; ++k)
            {
                BYTE b;
                if (!out.wild[k] && (!ReadByte(addr - out.lead + k, b) || b != out.bytes[k])) out.patched = true;
            }
            return true;
        }

        bool GuardedPattern(const ModuleInfo* m, uintptr_t addr, Pattern& out)
        {
            out.len = 0;
            out.patched = false;
            __try
            {
                return BuildPattern(m, addr, out);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) // a read error in the mapped file
            {
                return false;
            }
        }

        // Indented lines under a location: where to find it in IDA, and a byte pattern to search for.
        void WriteFindIt(Writer& w, uintptr_t addr, const char* indent, bool pattern)
        {
            const ModuleInfo* m = FindModule(addr);
            uintptr_t ida;
            w.Raw(indent);
            if (m && IdaAddress(addr, ida))
            {
                w.Printf("IDA " CRASH_PTR "   (in this process " CRASH_PTR ")", ida, addr);
            }
            else
                w.Printf("in this process " CRASH_PTR, addr);
            w.NewLine();
            if (!pattern || !m || m->kind == ModuleKind::System) return;
            static Pattern p;
            if (!GuardedPattern(m, addr, p)) return;
            w.Raw(indent);
            w.Raw("pattern ");
            for (int k = 0; k < p.len; ++k)
            {
                if (k) w.Raw(" ");
                if (p.wild[k]) w.Raw("?");
                else w.Printf("%02X", p.bytes[k]);
            }
            if (p.occurrence) w.Printf("  (not unique: match %d of %d in address order)", p.occurrence, p.matches);
            else w.Raw("  (unique)");
            if (p.lead) w.Printf("  (starts %d bytes before the address)", p.lead);
            if (p.patched) w.Raw("  (the code in memory differs from the file: hooked by a mod?)");
            w.NewLine();
        }

        // sections

        void WriteRedactedCommandLine(Writer& w, const wchar_t* cmd);

        void WriteSystem(Writer& w, const Environment& env, const CrashInfo& crash)
        {
            w.Heading("System");
            TIME_ZONE_INFORMATION tzi;
            DWORD tz = GetTimeZoneInformation(&tzi);
            LONG bias = -(tzi.Bias + (tz == TIME_ZONE_ID_DAYLIGHT ? tzi.DaylightBias : 0));
            const SYSTEMTIME& t = crash.localTime;
            w.Line("Time:          %04u-%02u-%02u %02u:%02u:%02u (UTC%c%02ld:%02ld)", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                   bias < 0 ? '-' : '+', std::labs(bias) / 60, std::labs(bias) % 60);

            wchar_t path[MAX_PATH * 2];
            DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
            w.Raw("Executable:    ");
            w.Wide(path, (int)n);
            BOOL wow64 = FALSE;
            IsWow64Process(GetCurrentProcess(), &wow64);
            w.Line(" (PID %lu, %s%s)", GetCurrentProcessId(), sizeof(void*) == 8 ? "64-bit" : "32-bit", wow64 ? " on WoW64" : "");
            ImageInfo exeInfo;
            if (ReadImageInfo((uintptr_t)GetModuleHandleW(nullptr), exeInfo))
            {
                w.Raw("Exe version:   ");
                WriteVersion(w, exeInfo);
                w.Raw(", ");
                WriteBuildDate(w, exeInfo.timestamp);
                w.NewLine();
            }
            w.Raw("Command line:  ");
            WriteRedactedCommandLine(w, GetCommandLineW());
            w.NewLine();

            n = GetModuleFileNameW(env.loader, path, MAX_PATH * 2);
            w.Raw("Loader:        ");
            w.Wide(path, (int)n);
            ImageInfo li;
            if (ReadImageInfo((uintptr_t)env.loader, li))
            {
                w.Raw(" (");
                WriteVersion(w, li);
                w.Raw(", ");
                WriteBuildDate(w, li.timestamp);
                w.Raw(")");
            }
            w.NewLine();

            FILETIME created, exited, kernel, user;
            if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
            {
                ULONGLONG secs = (SystemTimeNow() - ((ULARGE_INTEGER&)created).QuadPart) / 10000000ULL;
                w.Line("Uptime:        %llu:%02llu:%02llu", secs / 3600, (secs / 60) % 60, secs % 60);
            }

            using RtlGetVersionFn = LONG(WINAPI*)(RTL_OSVERSIONINFOW*);
            HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            RTL_OSVERSIONINFOW osv{ sizeof(osv) };
            if (auto rgv = (RtlGetVersionFn)GetProcAddress(ntdll, "RtlGetVersion")) rgv(&osv);
            wchar_t product[128] = L"Windows", display[64] = L"";
            DWORD size = sizeof(product), ubr = 0, ubrSize = sizeof(ubr);
            const wchar_t* key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
            RegGetValueW(HKEY_LOCAL_MACHINE, key, L"ProductName", RRF_RT_REG_SZ, nullptr, product, &size);
            size = sizeof(display);
            RegGetValueW(HKEY_LOCAL_MACHINE, key, L"DisplayVersion", RRF_RT_REG_SZ, nullptr, display, &size);
            RegGetValueW(HKEY_LOCAL_MACHINE, key, L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &ubrSize);
            if (osv.dwBuildNumber >= 22000 && !wcsncmp(product, L"Windows 10", 10)) product[9] = L'1'; // registry still says "Windows 10" on 11
            w.Raw("OS:            ");
            w.Wide(product);
            if (display[0])
            {
                w.Raw(" ");
                w.Wide(display);
            }
            w.Printf(" (%lu.%lu.%lu.%lu)", osv.dwMajorVersion, osv.dwMinorVersion, osv.dwBuildNumber, ubr);
            using WineVersionFn = const char*(__cdecl*)();
            if (auto wine = (WineVersionFn)GetProcAddress(ntdll, "wine_get_version")) w.Printf(", Wine %s", wine());
            w.NewLine();

            int regs[4];
            char brand[49] = {};
            __cpuid(regs, 0x80000000);
            if ((unsigned)regs[0] >= 0x80000004)
            {
                for (int i = 0; i < 3; ++i)
                {
                    __cpuid(regs, 0x80000002 + i);
                    memcpy(brand + i * 16, regs, 16);
                }
            }
            const char* b = brand;
            while (*b == ' ') ++b;
            SYSTEM_INFO si;
            GetNativeSystemInfo(&si);
            w.Line("CPU:           %s (%lu logical processors)", *b ? b : "unknown", si.dwNumberOfProcessors);

            MEMORYSTATUSEX ms{ sizeof(ms) };
            if (GlobalMemoryStatusEx(&ms))
            {
                w.Line("RAM:           %llu MB free of %llu MB (%lu%% in use)", ms.ullAvailPhys >> 20, ms.ullTotalPhys >> 20, ms.dwMemoryLoad);
                w.Line("Address space: %llu MB free of %llu MB", ms.ullAvailVirtual >> 20, ms.ullTotalVirtual >> 20);
            }
            PROCESS_MEMORY_COUNTERS_EX pmc{ sizeof(pmc) };
            if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc)))
                w.Line("Process:       %Iu MB private, %Iu MB working set (peak %Iu MB)", pmc.PrivateUsage >> 20, pmc.WorkingSetSize >> 20,
                       pmc.PeakWorkingSetSize >> 20);
            DWORD handles = 0;
            if (GetProcessHandleCount(GetCurrentProcess(), &handles)) w.Line("Handles:       %lu", handles);
        }

        void WriteRegister(Writer& w, const char* name, uintptr_t v)
        {
            w.Printf("%-6s " CRASH_PTR, name, v);
            if (const ModuleInfo* m = FindModule(v))
            {
                w.Printf("  -> %ls+0x%IX", m->Name(), (size_t)(v - m->base));
                WriteIda(w, v, " (IDA ");
                if (PreferredBase(m)) w.Raw(")");
            }
            w.NewLine();
        }

        void WriteRegisters(Writer& w, const CONTEXT* c)
        {
            w.Heading("Registers");
#ifdef _WIN64
            const char* names[] = { "RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP", "RSP", "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15", "RIP" };
            uintptr_t values[] = { c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->Rsp, c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15, c->Rip };
#else
            const char* names[] = { "EAX", "EBX", "ECX", "EDX", "ESI", "EDI", "EBP", "ESP", "EIP" };
            uintptr_t values[] = { c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp, c->Eip };
#endif
            for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) WriteRegister(w, names[i], values[i]);
            DWORD f = c->EFlags;
            w.Line("EFLAGS 0x%08lX  [%s%s%s%s%s%s%s ]", f, f & 0x001 ? " CF" : "", f & 0x004 ? " PF" : "", f & 0x010 ? " AF" : "", f & 0x040 ? " ZF" : "",
                   f & 0x080 ? " SF" : "", f & 0x400 ? " DF" : "", f & 0x800 ? " OF" : "");
#ifndef _WIN64
            w.Line("CS %04lX  DS %04lX  ES %04lX  FS %04lX  GS %04lX  SS %04lX", c->SegCs, c->SegDs, c->SegEs, c->SegFs, c->SegGs, c->SegSs);
            if (c->ContextFlags & CONTEXT_EXTENDED_REGISTERS)
            {
                // FXSAVE layout: XMM0-7 at offset 160, 16 bytes each
                for (int i = 0; i < 8; ++i)
                {
                    const float* x = (const float*)(c->ExtendedRegisters + 160 + i * 16);
                    w.Line("XMM%d   %08X %08X %08X %08X  [ %g %g %g %g ]", i, ((const unsigned*)x)[0], ((const unsigned*)x)[1], ((const unsigned*)x)[2],
                           ((const unsigned*)x)[3], x[0], x[1], x[2], x[3]);
                }
            }
#else
            for (int i = 0; i < 16; ++i)
            {
                const float* x = (const float*)(&c->Xmm0 + i);
                w.Line("XMM%-2d  %08X %08X %08X %08X  [ %g %g %g %g ]", i, ((const unsigned*)x)[0], ((const unsigned*)x)[1], ((const unsigned*)x)[2],
                       ((const unsigned*)x)[3], x[0], x[1], x[2], x[3]);
            }
#endif
        }

        void WriteCodeBytes(Writer& w, uintptr_t ip)
        {
            w.Heading("Code around the crash address");
            w.Line("(bytes in memory, [..] is the crash address; rows start at the IDA address when the module is known)");
            for (int row = -1; row < 2; ++row)
            {
                uintptr_t start = ip + row * 16, ida;
                if (IdaAddress(start, ida)) w.Printf("IDA " CRASH_PTR " ", ida);
                else w.Printf(CRASH_PTR " ", start);
                for (int i = 0; i < 16; ++i)
                {
                    BYTE b;
                    w.Raw(start + i == ip ? "[" : start + i == ip + 1 && i ? "]" : " ");
                    if (ReadByte(start + i, b)) w.Printf("%02X", b);
                    else w.Raw("??");
                }
                if (start + 15 == ip) w.Raw("]");
                w.NewLine();
            }
        }

        void WriteStackMemory(Writer& w, uintptr_t sp)
        {
            w.Heading("Stack memory");
            uintptr_t top = StackTop(sp);
            for (int i = 0; i < 64 && sp + i * sizeof(uintptr_t) + sizeof(uintptr_t) <= top; ++i)
            {
                uintptr_t at = sp + i * sizeof(uintptr_t), v;
                if (!ReadPtr(at, v)) break;
                w.Printf(CRASH_PTR "  " CRASH_PTR, at, v);
                if (const ModuleInfo* m = FindModule(v))
                {
                    w.Printf("  %ls+0x%IX", m->Name(), (size_t)(v - m->base));
                    WriteIda(w, v, " (IDA ");
                    if (PreferredBase(m)) w.Raw(")");
                }
                w.NewLine();
            }
        }

        // works without symbols or frame pointers
        void WriteStackScan(Writer& w, const Environment& env, uintptr_t sp)
        {
            w.Heading("Possible return addresses (stack scan)");
            w.Line("(code addresses found on the stack, newest first, system DLLs left out; may include stale values)");
            uintptr_t top = StackTop(sp);
            int found = 0;
            for (uintptr_t at = sp; at + sizeof(uintptr_t) <= top && at < sp + 64 * 1024 && found < 32; at += sizeof(uintptr_t))
            {
                uintptr_t v;
                if (!ReadPtr(at, v)) break;
                const ModuleInfo* m = FindModule(v);
                if (!m || m->kind == ModuleKind::System || !IsExecutable(v) || !AfterCall(v)) continue;
                w.Printf("[" CRASH_PTR "] ", at);
                WriteLocation(w, env, v);
                const char* kind = ModuleKindName(m->kind);
                if (m->kind == ModuleKind::Plugin || m->kind == ModuleKind::Loader) w.Printf("  <%s>", kind);
                WriteIda(w, v);
                w.NewLine();
                ++found;
            }
            if (!found) w.Line("(none found)");
        }

        // Launchers pass session tokens and passwords on the command line (-AUTH_PASSWORD=..., -token ...),
        // and users upload these reports. Values of such arguments are replaced.
        void WriteRedactedCommandLine(Writer& w, const wchar_t* cmd)
        {
            constexpr size_t kMax = 1024;
            size_t total = wcslen(cmd), n = total > kMax ? kMax : total;
            auto lowerEq = [](wchar_t c) { return c >= L'A' && c <= L'Z' ? wchar_t(c - L'A' + L'a') : c; };
            auto sensitive = [&](const wchar_t* s, size_t len) {
                wchar_t low[64];
                size_t m = len < 63 ? len : 63;
                for (size_t i = 0; i < m; ++i) low[i] = lowerEq(s[i]);
                low[m] = 0;
                for (const wchar_t* word : { L"token", L"password", L"passwd", L"secret", L"auth_", L"apikey", L"api_key", L"sessionid", L"session_id", L"ticket", L"credential" })
                    if (wcsstr(low, word)) return true;
                return false;
            };
            size_t i = 0;
            bool redactNext = false;
            while (i < n)
            {
                while (i < n && cmd[i] == L' ') w.Wide(L" ", 1), ++i;
                if (i >= n) break;
                // one argument, quotes included
                size_t start = i;
                bool quoted = false;
                for (; i < n; ++i)
                {
                    if (cmd[i] == L'"') quoted = !quoted;
                    else if (cmd[i] == L' ' && !quoted) break;
                }
                size_t len = i - start;
                if (redactNext)
                {
                    w.Raw("<redacted>");
                    redactNext = false;
                    continue;
                }
                if (sensitive(cmd + start, len))
                {
                    size_t sep = 0;
                    while (sep < len && cmd[start + sep] != L'=' && cmd[start + sep] != L':') ++sep;
                    if (sep < len)
                    {
                        w.Wide(cmd + start, (int)(sep + 1));
                        w.Raw("<redacted>");
                    }
                    else
                    {
                        w.Wide(cmd + start, (int)len);
                        redactNext = true; // -password value
                    }
                    continue;
                }
                w.Wide(cmd + start, (int)len);
            }
            if (total > kMax) w.Raw(" ...");
        }

        void WriteThreads(Writer& w, const Environment& env, DWORD crashThread)
        {
            w.Heading("Other threads");
            // GetThreadDescription allocates on the process heap, which the crashing thread may hold; the
            // underlying query writes into a buffer of ours instead
            using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
            auto queryThread = (NtQueryInformationThreadFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
            constexpr ULONG kThreadNameInformation = 38;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE) return;
            THREADENTRY32 te{ sizeof(te) };
            DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
            int count = 0;
            for (BOOL ok = Thread32First(snap, &te); ok && count < 256; ok = Thread32Next(snap, &te))
            {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || te.th32ThreadID == crashThread) continue;
                ++count;
                w.Printf("Thread %5lu  ", te.th32ThreadID);
                HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (!th)
                {
                    w.Line("(cannot open)");
                    continue;
                }
                CONTEXT c{};
                c.ContextFlags = CONTEXT_CONTROL;
                bool got = false;
                if (SuspendThread(th) != (DWORD)-1)
                {
                    got = GetThreadContext(th, &c) != FALSE;
                    ResumeThread(th);
                }
                if (got)
                {
#ifdef _WIN64
                    WriteLocation(w, env, c.Rip);
                    WriteIda(w, c.Rip);
#else
                    WriteLocation(w, env, c.Eip);
                    WriteIda(w, c.Eip);
#endif
                }
                else
                    w.Raw("(no context)");
                struct
                {
                    UNICODE_STRING name;
                    wchar_t text[256];
                } desc{};
                if (queryThread && queryThread(th, kThreadNameInformation, &desc, sizeof(desc), nullptr) >= 0 && desc.name.Buffer && desc.name.Length)
                {
                    w.Raw("  \"");
                    w.Wide(desc.name.Buffer, desc.name.Length / sizeof(wchar_t));
                    w.Raw("\"");
                }
                w.NewLine();
                CloseHandle(th);
            }
            CloseHandle(snap);
            if (!count) w.Line("(none)");
            w.Line("(full call stacks of all threads are in the minidump)");
        }

        void WriteModules(Writer& w, const Environment& env, bool pluginsOnly)
        {
            w.Heading(pluginsOnly ? "Plugins" : "Loaded modules");
            w.Line("%-*s  %-*s  %-6s  %-16s %-8s  %s", (int)(sizeof(void*) * 4 + 5), "address range in this process", (int)(sizeof(void*) * 2 + 2),
                   "IDA base", "kind", "file version", "pe time", "path");
            int shown = 0;
            for (int i = 0; i < g_moduleCount; ++i)
            {
                const ModuleInfo& m = g_modules[i];
                if (pluginsOnly && m.kind != ModuleKind::Plugin) continue;
                ++shown;
                ImageInfo ii;
                bool img = ReadImageInfo(m.base, ii);
                w.Printf(CRASH_PTR "-" CRASH_PTR "  ", m.base, m.end);
                if (uintptr_t pb = PreferredBase(&m)) w.Printf(CRASH_PTR "  ", pb);
                else w.Printf("%-*s  ", (int)(sizeof(void*) * 2 + 2), "?");
                w.Printf("%-6s  ", ModuleKindName(m.kind));
                char ver[48] = "-";
                if (img && ii.hasVersion)
                    sprintf_s(ver, "%u.%u.%u.%u", HIWORD(ii.version.dwFileVersionMS), LOWORD(ii.version.dwFileVersionMS), HIWORD(ii.version.dwFileVersionLS),
                              LOWORD(ii.version.dwFileVersionLS));
                w.Printf("%-16s ", ver);
                if (img) w.Printf("%08lX", ii.timestamp); // symbol server key, together with the image size
                else w.Raw("        ");
                w.Raw("  ");
                w.Wide(m.path);
                if (img && ii.pdb[0]) w.Printf("  (pdb: %s)", ii.pdb);
                w.NewLine();
            }
            if (!shown) w.Line("(none)");
            (void)env;
        }
    }

    // report

    void WriteLog(Writer& w, const Environment& env, const CrashInfo& crash)
    {
        const EXCEPTION_RECORD* er = crash.ep->ExceptionRecord;
        const CONTEXT* ctx = crash.ep->ContextRecord;
#ifdef _WIN64
        uintptr_t ip = ctx->Rip, sp = ctx->Rsp;
#else
        uintptr_t ip = ctx->Eip, sp = ctx->Esp;
#endif
        g_insideLoader = crash.insideLoader;
        CollectModules(env);
        InitSymbols(env);
        WalkStack(env, ctx);

        uintptr_t faultAddr = (uintptr_t)er->ExceptionAddress;
        const ModuleInfo* faultModule = FindModule(faultAddr);
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t* exeName = wcsrchr(exe, L'\\') ? wcsrchr(exe, L'\\') + 1 : exe;

        w.Line("Ultimate ASI Loader crash report");
        w.Line("================================");
        w.NewLine();
        w.Line("How to read the addresses:");
        w.Line("  game.exe+0x1234   offset from the start of the module, the same in every run");
        w.Line("  IDA 0x00401234    the same place in IDA, Ghidra or x64dbg with the module at its own image base: press G and paste it");
        w.Line("  pattern 8B ? ...  bytes of the module file at that place, ? for bytes that change (relocations, call and jump targets);");
        w.Line("                    in IDA: Search > Sequence of bytes; with hooking libraries: hook::pattern(\"...\")");
        w.Line("  in this process   the address in memory during this run; Windows loads modules at random addresses (ASLR),");
        w.Line("                    so it only matters for the minidump and the stack and register values below");

        w.Heading("Summary");
        w.Raw("Crash:     ");
        w.Wide(exeName);
        w.Raw(" stopped with ");
        WriteExceptionText(w, er, env);
        w.NewLine();
        w.Raw("Location:  ");
        WriteLocation(w, env, faultAddr);
        if (faultModule && faultModule->kind != ModuleKind::Other) w.Printf("  <%s>", ModuleKindName(faultModule->kind));
        w.NewLine();
        WriteFindIt(w, faultAddr, "           ", true);
        // Crashed inside Windows (RaiseException for C++ exceptions, bad pointer passed to an API).
        // Blame the first frame outside the system DLLs.
        if (!faultModule || faultModule->kind == ModuleKind::System)
        {
            for (int i = 0; i < g_frameCount; ++i)
            {
                const ModuleInfo* m = FindModule(g_frames[i]);
                if (!m || m->kind == ModuleKind::System) continue;
                wchar_t sym[128];
                if (SymbolName(env, g_frames[i], sym, 128) && (!wcscmp(sym, L"_CxxThrowException") || !wcscmp(sym, L"CxxThrowException"))) continue;
                w.Raw("Caller:    ");
                WriteLocation(w, env, g_frames[i]);
                if (m->kind != ModuleKind::Other) w.Printf("  <%s>", ModuleKindName(m->kind));
                w.NewLine();
                WriteFindIt(w, g_frames[i], "           ", true);
                break;
            }
        }
        {
            // a .cxx snippet crashed or called what crashed
            char text[512];
            bool found = DescribeCode(faultAddr, text, sizeof(text));
            for (int i = 0; i < g_frameCount && !found; ++i)
                found = DescribeCode(g_frames[i], text, sizeof(text));
            if (found)
            {
                w.Raw("Snippet:   ");
                w.Raw(text);
                w.NewLine();
            }
        }
        w.Printf("Thread:    %lu", crash.threadId);
        if (crash.threadId == GetThreadId(GetCurrentThread())) w.Raw(" (reporter)");
        w.NewLine();
        if (crash.crashedInLoader) w.Line("Loader:    the crash happened while Windows was loading a DLL (in a DllMain or a DLL load notification)");
        if (const SecondException* s = crash.second)
        {
            if (s->inHandler) w.Raw("Then:      the game's crash handler crashed itself with ");
            else if (s->threadId == crash.threadId) w.Raw("Then:      while the game's crash handler ran, a second exception happened on this thread: ");
            else w.Printf("Then:      while the game's crash handler ran, a second exception happened on thread %lu: ", s->threadId);
            WriteExceptionText(w, &s->record, env);
            w.NewLine();
            w.Raw("           at ");
            WriteLocation(w, env, (uintptr_t)s->record.ExceptionAddress);
            w.NewLine();
            w.Line("           (a result of the crash above; this report and the minidump are for the crash above)");
        }

        const ModuleInfo* involved[16];
        int nInvolved = 0;
        auto addInvolved = [&](const ModuleInfo* m) {
            if (!m || m->kind != ModuleKind::Plugin) return;
            for (int i = 0; i < nInvolved; ++i)
                if (involved[i] == m) return;
            if (nInvolved < 16) involved[nInvolved++] = m;
        };
        addInvolved(faultModule);
        for (int i = 0; i < g_frameCount; ++i) addInvolved(FindModule(g_frames[i]));
        if (faultModule && faultModule->kind == ModuleKind::Plugin)
        {
            w.Raw("Cause:     the crash happened inside the plugin ");
            w.Wide(faultModule->path + (StartsWithI(faultModule->path, env.loaderDir) ? wcslen(env.loaderDir) : 0));
            w.Line(". Update or remove it to confirm.");
        }
        else if (nInvolved)
        {
            w.Raw("Involved:  plugins on the call stack (most recent first): ");
            for (int i = 0; i < nInvolved; ++i)
            {
                if (i) w.Raw(", ");
                w.Wide(involved[i]->Name());
            }
            w.NewLine();
        }
        if (er->ExceptionCode == 0xC00000FD) w.Line("Hint:      a stack overflow is usually caused by endless recursion.");
        MEMORYSTATUSEX ms{ sizeof(ms) };
        if (GlobalMemoryStatusEx(&ms) && ms.ullAvailVirtual < (64ull << 20))
            w.Line("Hint:      the process is almost out of address space (%llu MB left); try fewer or lighter mods%s.", ms.ullAvailVirtual >> 20,
                   sizeof(void*) == 4 ? " or a large address aware executable" : "");

        WriteSystem(w, env, crash);

        w.Heading("Exception");
        int depth = 0;
        for (const EXCEPTION_RECORD* r = er; r && depth < 8; r = r->ExceptionRecord, ++depth)
        {
            if (depth) w.Raw("Caused by: ");
            WriteExceptionText(w, r, env);
            w.NewLine();
            w.Raw("Address:   ");
            WriteLocation(w, env, (uintptr_t)r->ExceptionAddress);
            w.NewLine();
            WriteFindIt(w, (uintptr_t)r->ExceptionAddress, "           ", false);
            w.Printf("Flags:     0x%08lX%s", r->ExceptionFlags, (r->ExceptionFlags & EXCEPTION_NONCONTINUABLE) ? " (non-continuable)" : "");
            w.NewLine();
            for (DWORD i = 0; i < r->NumberParameters && i < EXCEPTION_MAXIMUM_PARAMETERS; ++i)
                w.Line("Param[%lu]:  " CRASH_PTR, i, (uintptr_t)r->ExceptionInformation[i]);
        }
        if (faultModule)
        {
            w.Raw("Module:    ");
            w.Wide(faultModule->path);
            ImageInfo ii;
            if (ReadImageInfo(faultModule->base, ii))
            {
                w.Raw(" (version ");
                WriteVersion(w, ii);
                w.Raw(", ");
                WriteBuildDate(w, ii.timestamp);
                w.Raw(")");
            }
            w.NewLine();
        }
        if (const SecondException* s = crash.second)
        {
            const EXCEPTION_RECORD* r = &s->record;
            w.Heading("Second exception (while the game's crash handler ran)");
            WriteExceptionText(w, r, env);
            w.NewLine();
            w.Printf("Thread:    %lu", s->threadId);
            if (s->inHandler) w.Raw(" (in the crash handler)");
            w.NewLine();
            w.Raw("Address:   ");
            WriteLocation(w, env, (uintptr_t)r->ExceptionAddress);
            w.NewLine();
            WriteFindIt(w, (uintptr_t)r->ExceptionAddress, "           ", false);
            w.Printf("Flags:     0x%08lX%s", r->ExceptionFlags, (r->ExceptionFlags & EXCEPTION_NONCONTINUABLE) ? " (non-continuable)" : "");
            w.NewLine();
            for (DWORD i = 0; i < r->NumberParameters && i < EXCEPTION_MAXIMUM_PARAMETERS; ++i)
                w.Line("Param[%lu]:  " CRASH_PTR, i, (uintptr_t)r->ExceptionInformation[i]);
        }

        w.Heading("Call stack");
        if (g_insideLoader) w.Line("(no symbols: dbghelp can't be used while Windows is loading a DLL on the crashed thread)");
        else if (!g_symbols) w.Line("(symbols unavailable: dbghelp.dll could not be initialized)");
        w.Line("(newest first; below frame #00 the addresses are return addresses, just after the call)");
        for (int i = 0, patterns = 0; i < g_frameCount; ++i)
        {
            w.Printf("#%02d  ", i);
            WriteLocation(w, env, g_frames[i]);
            const ModuleInfo* m = FindModule(g_frames[i]);
            if (m && m->kind != ModuleKind::Other) w.Printf("  <%s>", ModuleKindName(m->kind));
            w.NewLine();
            WriteFindIt(w, g_frames[i], "     ", patterns++ < 32);
            // recursion: the same return address again and again
            int same = 0;
            while (i + 1 < g_frameCount && g_frames[i + 1] == g_frames[i]) ++i, ++same;
            if (same) w.Line("     ... the same frame %d more time%s (recursion)", same, same == 1 ? "" : "s");
        }

        WriteStackScan(w, env, sp);
        WriteRegisters(w, ctx);
        WriteCodeBytes(w, ip);
        WriteStackMemory(w, sp);
        WriteThreads(w, env, crash.threadId);
        WriteModules(w, env, true);
        WriteModules(w, env, false);

        w.NewLine();
        if (w.Truncated()) w.Line("[report truncated]");
        w.Line("End of report.");
        CloseImage();
        CleanupSymbols(env);
    }
}
