#include "diagnose.hpp"
#include "../core/loader.hpp"
#include "../core/paths.hpp"
#include "../core/pe.hpp"
#include "../core/strings.hpp"
#include <winternl.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cwctype>
#include <unordered_set>

namespace ual::plugins
{
    namespace
    {
        // LoadWatch

        using LdrLoadDllFn = LONG(NTAPI*)(PWSTR, PULONG, PUNICODE_STRING, PVOID*);
        LdrLoadDllFn oLdrLoadDll = nullptr;
        std::atomic<DWORD> g_watchThread = 0; // 0: no LoadWatch
        int g_watchDepth = 0;
        std::vector<FailedLoad> g_watchFailures;

        // Windows DLLs probe for optional DLLs; only loads asked for by the plugin or its own DLLs count
        bool LoadedForWindows()
        {
            static const HMODULE skip[] = { GetModuleHandleW(L"ntdll.dll"), GetModuleHandleW(L"kernelbase.dll"), GetModuleHandleW(L"kernel32.dll") };
            wchar_t windows[MAX_PATH], path[MAX_PATH];
            UINT windowsLength = GetWindowsDirectoryW(windows, MAX_PATH);
            void* frames[16];
            USHORT count = RtlCaptureStackBackTrace(0, _countof(frames), frames, nullptr);
            for (USHORT i = 0; i < count; ++i)
            {
                HMODULE m = nullptr;
                if (IsSelfAddress(frames[i]) ||
                    !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)frames[i], &m) ||
                    std::find(std::begin(skip), std::end(skip), m) != std::end(skip))
                    continue;
                DWORD length = GetModuleFileNameW(m, path, MAX_PATH);
                return windowsLength && length > windowsLength && _wcsnicmp(path, windows, windowsLength) == 0 && path[windowsLength] == L'\\';
            }
            return false;
        }

        LONG NTAPI WatchLdrLoadDll(PWSTR searchPath, PULONG characteristics, PUNICODE_STRING name, PVOID* base)
        {
            if (g_watchThread.load(std::memory_order_relaxed) != GetCurrentThreadId()) return oLdrLoadDll(searchPath, characteristics, name, base);
            ++g_watchDepth;
            LONG status = oLdrLoadDll(searchPath, characteristics, name, base);
            --g_watchDepth;
            // depth 0 is the plugin itself
            if (status < 0 && g_watchDepth > 0 && name && name->Buffer && name->Length && !LoadedForWindows())
                g_watchFailures.push_back({ std::wstring(name->Buffer, name->Length / sizeof(wchar_t)), status });
            return status;
        }

        // Every LoadLibrary variant reaches LdrLoadDll through this import of kernelbase.dll. Swapping one pointer
        // needs no thread suspension, unlike an inline hook, so watching costs nothing measurable.
        void** g_watchSlot = nullptr;

        void** KernelBaseLdrLoadDllSlot()
        {
            static void** slot = []() -> void** {
                void** found = nullptr;
                if (HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll"))
                    pe::ForEachImport(pe::Image(kernelbase), [&](const pe::ImportSlot& s) {
                        if (s.dll != "ntdll.dll" || !s.name || strcmp(s.name, "LdrLoadDll")) return true;
                        found = s.slot;
                        return false;
                    });
                return found;
            }();
            return slot;
        }

        // PE files

        constexpr WORD kProcessMachine =
#ifdef _WIN64
            IMAGE_FILE_MACHINE_AMD64;
#else
            IMAGE_FILE_MACHINE_I386;
#endif
        constexpr int kMaxDepth = 8; // DLLs that need DLLs

        const wchar_t* Bits(WORD machine)
        {
            switch (machine)
            {
                case IMAGE_FILE_MACHINE_I386: return L"32-bit";
                case IMAGE_FILE_MACHINE_AMD64:
                case IMAGE_FILE_MACHINE_ARM64:
                case IMAGE_FILE_MACHINE_IA64: return L"64-bit";
                case 0: return L"not a valid DLL";
                default: return L"for another processor";
            }
        }

        struct Function
        {
            std::string name; // empty: by ordinal
            WORD ordinal = 0;

            std::wstring Text() const { return name.empty() ? L"ordinal " + std::to_wstring(ordinal) : AnsiToWide(name); }
        };

        struct ImportedDll
        {
            std::string name;
            std::vector<Function> functions;
            bool delay = false;
        };

        // A PE file mapped read-only. Everything read from it is bounds checked.
        class PeFile
        {
        public:
            explicit PeFile(const std::wstring& path)
            {
                file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file_ == INVALID_HANDLE_VALUE) return;
                LARGE_INTEGER size;
                if (!GetFileSizeEx(file_, &size) || size.QuadPart < (LONGLONG)sizeof(IMAGE_DOS_HEADER) || size.QuadPart > 0x40000000) return;
                size_ = (size_t)size.QuadPart;
                mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
                if (mapping_) view_ = (const BYTE*)MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0);
                if (view_) Parse();
            }

            ~PeFile()
            {
                if (view_) UnmapViewOfFile(view_);
                if (mapping_) CloseHandle(mapping_);
                if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
            }

            PeFile(const PeFile&) = delete;
            PeFile& operator=(const PeFile&) = delete;

            bool Opened() const { return view_ != nullptr; }
            bool Valid() const { return valid_; }
            WORD Machine() const { return valid_ ? machine_ : 0; }

            std::vector<ImportedDll> Imports() const
            {
                std::vector<ImportedDll> out;
                if (!valid_) return out;
                if (DWORD rva = dirs_[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress)
                    for (int i = 0; i < 4096; ++i, rva += sizeof(IMAGE_IMPORT_DESCRIPTOR))
                    {
                        auto d = At<IMAGE_IMPORT_DESCRIPTOR>(rva);
                        if (!d || !d->Name) break;
                        if (const char* name = String(d->Name))
                            out.push_back({ name, Thunks(d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk, 0), false });
                    }
                if (DWORD rva = dirs_[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress)
                    for (int i = 0; i < 4096; ++i, rva += sizeof(IMAGE_DELAYLOAD_DESCRIPTOR))
                    {
                        auto d = At<IMAGE_DELAYLOAD_DESCRIPTOR>(rva);
                        if (!d || !d->DllNameRVA) break;
                        // old linkers wrote virtual addresses instead of RVAs
                        ULONGLONG base = d->Attributes.RvaBased ? 0 : imageBase_;
                        if (const char* name = String((DWORD)(d->DllNameRVA - base)))
                            out.push_back({ name, Thunks((DWORD)(d->ImportNameTableRVA - base), base), true });
                    }
                return out;
            }

            // forwarder: "dll.name" or "dll.#ordinal" for a forwarded export
            bool FindExport(const Function& f, std::string& forwarder) const
            {
                forwarder.clear();
                if (!valid_) return false;
                const auto& dir = dirs_[IMAGE_DIRECTORY_ENTRY_EXPORT];
                auto e = dir.VirtualAddress ? At<IMAGE_EXPORT_DIRECTORY>(dir.VirtualAddress) : nullptr;
                if (!e) return false;
                DWORD index = MAXDWORD;
                if (f.name.empty())
                {
                    if (f.ordinal >= e->Base) index = f.ordinal - e->Base;
                }
                else
                {
                    auto names = At<DWORD>(e->AddressOfNames, e->NumberOfNames);
                    auto ordinals = At<WORD>(e->AddressOfNameOrdinals, e->NumberOfNames);
                    if (!names || !ordinals) return false;
                    for (DWORD i = 0; i < e->NumberOfNames; ++i)
                        if (const char* s = String(names[i]); s && f.name == s)
                        {
                            index = ordinals[i];
                            break;
                        }
                }
                if (index >= e->NumberOfFunctions) return false;
                auto functions = At<DWORD>(e->AddressOfFunctions, e->NumberOfFunctions);
                if (!functions || !functions[index]) return false;
                DWORD rva = functions[index];
                if (rva >= dir.VirtualAddress && rva - dir.VirtualAddress < dir.Size)
                    if (const char* s = String(rva)) forwarder = s;
                return true;
            }

        private:
            HANDLE file_ = INVALID_HANDLE_VALUE;
            HANDLE mapping_ = nullptr;
            const BYTE* view_ = nullptr;
            size_t size_ = 0;
            bool valid_ = false;
            bool pe64_ = false;
            WORD machine_ = 0;
            ULONGLONG imageBase_ = 0;
            DWORD headersSize_ = 0;
            IMAGE_DATA_DIRECTORY dirs_[IMAGE_NUMBEROF_DIRECTORY_ENTRIES]{};
            const IMAGE_SECTION_HEADER* sections_ = nullptr;
            WORD sectionCount_ = 0;

            template<class T>
            const T* Ptr(size_t offset, size_t count = 1) const
            {
                return offset <= size_ && count <= (size_ - offset) / sizeof(T) ? reinterpret_cast<const T*>(view_ + offset) : nullptr;
            }

            void Parse()
            {
                auto dos = Ptr<IMAGE_DOS_HEADER>(0);
                if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0) return;
                size_t nt = (size_t)dos->e_lfanew;
                auto signature = Ptr<DWORD>(nt);
                auto header = Ptr<IMAGE_FILE_HEADER>(nt + sizeof(DWORD));
                if (!signature || *signature != IMAGE_NT_SIGNATURE || !header) return;
                size_t optional = nt + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
                auto magic = Ptr<WORD>(optional);
                if (!magic) return;
                DWORD dirCount = 0;
                const IMAGE_DATA_DIRECTORY* dirs = nullptr;
                if (*magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)
                {
                    auto o = Ptr<IMAGE_OPTIONAL_HEADER64>(optional);
                    if (!o) return;
                    pe64_ = true;
                    imageBase_ = o->ImageBase;
                    headersSize_ = o->SizeOfHeaders;
                    dirCount = o->NumberOfRvaAndSizes;
                    dirs = o->DataDirectory;
                }
                else if (*magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC)
                {
                    auto o = Ptr<IMAGE_OPTIONAL_HEADER32>(optional);
                    if (!o) return;
                    imageBase_ = o->ImageBase;
                    headersSize_ = o->SizeOfHeaders;
                    dirCount = o->NumberOfRvaAndSizes;
                    dirs = o->DataDirectory;
                }
                else
                    return;
                std::copy_n(dirs, (std::min)(dirCount, (DWORD)IMAGE_NUMBEROF_DIRECTORY_ENTRIES), dirs_);
                sectionCount_ = header->NumberOfSections;
                sections_ = Ptr<IMAGE_SECTION_HEADER>(optional + header->SizeOfOptionalHeader, sectionCount_);
                if (!sections_) return;
                machine_ = header->Machine;
                valid_ = true;
            }

            // file offset of an RVA, SIZE_MAX if it isn't in the file
            size_t Offset(DWORD rva) const
            {
                if (rva < headersSize_) return rva;
                for (WORD i = 0; i < sectionCount_; ++i)
                {
                    const auto& s = sections_[i];
                    if (rva < s.VirtualAddress) continue;
                    DWORD delta = rva - s.VirtualAddress;
                    if (delta >= (std::max)(s.Misc.VirtualSize, s.SizeOfRawData)) continue;
                    return delta < s.SizeOfRawData ? (size_t)s.PointerToRawData + delta : SIZE_MAX;
                }
                return SIZE_MAX;
            }

            template<class T>
            const T* At(DWORD rva, size_t count = 1) const
            {
                size_t offset = Offset(rva);
                return offset == SIZE_MAX ? nullptr : Ptr<T>(offset, count);
            }

            const char* String(DWORD rva) const
            {
                size_t offset = Offset(rva);
                if (offset >= size_) return nullptr;
                auto s = reinterpret_cast<const char*>(view_ + offset);
                return memchr(s, 0, (std::min)(size_ - offset, (size_t)4096)) ? s : nullptr;
            }

            std::vector<Function> Thunks(DWORD rva, ULONGLONG base) const
            {
                std::vector<Function> out;
                size_t step = pe64_ ? sizeof(ULONGLONG) : sizeof(DWORD);
                for (int i = 0; i < 65536 && rva; ++i, rva += (DWORD)step)
                {
                    ULONGLONG value;
                    bool byOrdinal;
                    if (pe64_)
                    {
                        auto t = At<ULONGLONG>(rva);
                        if (!t || !*t) break;
                        value = *t;
                        byOrdinal = (value & IMAGE_ORDINAL_FLAG64) != 0;
                    }
                    else
                    {
                        auto t = At<DWORD>(rva);
                        if (!t || !*t) break;
                        value = *t;
                        byOrdinal = (value & IMAGE_ORDINAL_FLAG32) != 0;
                    }
                    if (byOrdinal)
                        out.push_back({ {}, (WORD)(value & 0xFFFF) });
                    else if (const char* name = String((DWORD)(value - base) + sizeof(WORD))) // IMAGE_IMPORT_BY_NAME
                        out.push_back({ name, 0 });
                }
                return out;
            }
        };

        // resolving DLL names like the Windows loader

        struct Candidate
        {
            std::wstring path;
            WORD machine; // 0: not a valid DLL
        };

        struct Resolved
        {
            enum class Kind
            {
                Missing,
                Loaded,  // a module of that name is loaded already
                File,
                Virtual, // API set or side-by-side assembly
            } kind = Kind::Missing;
            std::wstring path;
            HMODULE module = nullptr;
            bool system = false;              // part of Windows or a system-wide runtime: not checked further
            std::vector<Candidate> unusable;  // files of that name Windows skipped
        };

        class Resolver
        {
        public:
            Resolver(const SearchPaths& search, const std::wstring& pluginPath) : search_(search)
            {
                HKEY key;
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Control\\Session Manager\\KnownDLLs", 0, KEY_READ, &key) == ERROR_SUCCESS)
                {
                    wchar_t name[256];
                    wchar_t value[MAX_PATH];
                    for (DWORD i = 0;; ++i)
                    {
                        DWORD nameLength = _countof(name), valueSize = sizeof(value) - sizeof(wchar_t), type = 0;
                        LSTATUS st = RegEnumValueW(key, i, name, &nameLength, nullptr, &type, (BYTE*)value, &valueSize);
                        if (st == ERROR_NO_MORE_ITEMS) break;
                        if (st != ERROR_SUCCESS || type != REG_SZ) continue;
                        value[valueSize / sizeof(wchar_t)] = 0;
                        knownDlls_.push_back(ToLower(value));
                    }
                    RegCloseKey(key);
                }
                // the plugin's own manifest, e.g. for the Visual C++ 2005 and 2008 runtimes
                ACTCTXW ctx{ sizeof(ctx) };
                ctx.dwFlags = ACTCTX_FLAG_RESOURCE_NAME_VALID;
                ctx.lpSource = pluginPath.c_str();
                ctx.lpResourceName = MAKEINTRESOURCEW(2); // ISOLATIONAWARE_MANIFEST_RESOURCE_ID
                actCtx_ = CreateActCtxW(&ctx);
            }

            ~Resolver()
            {
                if (actCtx_ != INVALID_HANDLE_VALUE) ReleaseActCtx(actCtx_);
            }

            Resolver(const Resolver&) = delete;
            Resolver& operator=(const Resolver&) = delete;

            const SearchPaths& Search() const { return search_; }

            bool IsSystem(const std::wstring& path) const
            {
                return std::any_of(search_.system.begin(), search_.system.end(), [&](const std::wstring& dir) { return IStartsWith(path, dir); });
            }

            Resolved Resolve(std::wstring name) const
            {
                Resolved r;
                if (name.find_first_of(L"\\/") != std::wstring::npos) // LoadLibrary with a path
                {
                    Check(name, r);
                    return r;
                }
                if (name.find(L'.') == std::wstring::npos) name += L".dll";
                auto lower = ToLower(name);
                if (lower.starts_with(L"api-ms-") || lower.starts_with(L"ext-ms-") || Redirected(name))
                {
                    r.kind = Resolved::Kind::Virtual;
                    return r;
                }
                if (HMODULE m = GetModuleHandleW(name.c_str()))
                {
                    r.kind = Resolved::Kind::Loaded;
                    r.module = m;
                    r.path = ModulePath(m);
                    r.system = IsSystem(r.path);
                    return r;
                }
                // known DLLs come from the system folder only
                bool known = std::find(knownDlls_.begin(), knownDlls_.end(), lower) != knownDlls_.end() && !search_.system.empty();
                for (const auto& dir : known ? std::vector<std::wstring>{ search_.system.front() } : search_.dirs)
                    if (Check(dir + name, r)) return r;
                return r;
            }

        private:
            const SearchPaths& search_;
            std::vector<std::wstring> knownDlls_;
            HANDLE actCtx_ = INVALID_HANDLE_VALUE;

            // Windows skips files of the other architecture and keeps searching
            bool Check(const std::wstring& path, Resolved& r) const
            {
                if (!FileExists(path)) return false;
                PeFile pe(path);
                if (!pe.Opened()) return false;
                if (pe.Machine() != kProcessMachine)
                {
                    r.unusable.push_back({ path, pe.Machine() });
                    return false;
                }
                r.kind = Resolved::Kind::File;
                r.path = path;
                r.system = IsSystem(path);
                return true;
            }

            bool Redirected(const std::wstring& name) const
            {
                ACTCTX_SECTION_KEYED_DATA data{ sizeof(data) };
                if (FindActCtxSectionStringW(0, nullptr, ACTIVATION_CONTEXT_SECTION_DLL_REDIRECTION, name.c_str(), &data)) return true;
                if (actCtx_ == INVALID_HANDLE_VALUE) return false;
                ULONG_PTR cookie = 0;
                if (!ActivateActCtx(actCtx_, &cookie)) return false;
                data = { sizeof(data) };
                bool found = FindActCtxSectionStringW(0, nullptr, ACTIVATION_CONTEXT_SECTION_DLL_REDIRECTION, name.c_str(), &data) != FALSE;
                DeactivateActCtx(0, cookie);
                return found;
            }
        };

        // what is wrong

        enum class Cause
        {
            MissingDll,
            Unusable,        // only files of the other architecture or damaged ones
            MissingFunction,
        };

        struct Link
        {
            std::wstring name;
            std::wstring path; // empty if not found
        };

        struct Problem
        {
            Cause cause;
            std::vector<Link> chain; // the plugin first, the DLL with the problem last
            Resolved where;
            std::wstring function;   // MissingFunction
            bool delay = false;      // delay-loaded by the plugin
            bool runtime = false;    // loaded by the plugin while it started

            const std::wstring& Dll() const { return chain.back().name; }
            const std::wstring& Importer() const { return chain[chain.size() - 2].name; }
        };

        class Analysis
        {
        public:
            std::vector<Problem> problems;

            explicit Analysis(const Resolver& resolver) : resolver_(resolver) {}

            void Walk(const PeFile& pe, const std::vector<Link>& chain, int depth, bool delayToo)
            {
                for (const auto& dll : pe.Imports())
                    if (!dll.delay || delayToo) CheckDll(AnsiToWide(dll.name), dll.functions, chain, depth, dll.delay, false);
            }

            void CheckDll(const std::wstring& name, const std::vector<Function>& functions, const std::vector<Link>& chain, int depth, bool delay, bool runtime)
            {
                Resolved r = resolver_.Resolve(name);
                auto link = chain;
                link.push_back({ FileNameOf(name), r.path });
                auto add = [&](Cause cause, std::wstring function = {}) {
                    problems.push_back({ cause, link, r, std::move(function), delay, runtime });
                };
                switch (r.kind)
                {
                    case Resolved::Kind::Virtual: return;
                    case Resolved::Kind::Missing: return add(r.unusable.empty() ? Cause::MissingDll : Cause::Unusable);
                    case Resolved::Kind::Loaded:
                        for (const auto& f : functions)
                            if (!GetProcAddress(r.module, f.name.empty() ? MAKEINTRESOURCEA(f.ordinal) : f.name.c_str())) return add(Cause::MissingFunction, f.Text());
                        return;
                    case Resolved::Kind::File:
                    {
                        PeFile pe(r.path);
                        for (const auto& f : functions)
                            if (!HasExport(pe, f, depth)) return add(Cause::MissingFunction, f.Text());
                        if (!r.system && depth < kMaxDepth && visited_.insert(ToLower(r.path)).second) Walk(pe, link, depth + 1, false);
                        return;
                    }
                }
            }

        private:
            const Resolver& resolver_;
            std::unordered_set<std::wstring> visited_;

            bool HasExport(const PeFile& pe, const Function& f, int depth)
            {
                std::string forwarder;
                if (!pe.FindExport(f, forwarder)) return false;
                size_t dot = forwarder.rfind('.');
                if (forwarder.empty() || dot == std::string::npos || depth >= kMaxDepth) return true;
                // a forwarded export must exist in its target DLL
                Function target;
                if (forwarder[dot + 1] == '#') target.ordinal = (WORD)atoi(forwarder.c_str() + dot + 2);
                else target.name = forwarder.substr(dot + 1);
                Resolved r = resolver_.Resolve(AnsiToWide(forwarder.substr(0, dot)));
                if (r.kind == Resolved::Kind::Loaded) return GetProcAddress(r.module, target.name.empty() ? MAKEINTRESOURCEA(target.ordinal) : target.name.c_str()) != nullptr;
                if (r.kind != Resolved::Kind::File) return true;
                PeFile next(r.path);
                return HasExport(next, target, depth + 1);
            }
        };

        // where a DLL comes from

        struct Package
        {
            enum class Kind
            {
                None,
                DirectX,
                VisualCpp,
                VisualCppDebug, // comes only with Visual Studio
            } kind = Kind::None;
            std::wstring name;   // "DirectX End-User Runtime"
            std::wstring button;
            std::wstring url;
        };

        // "d3dx9_43" with prefix "d3dx9_" -> 43, -1 if the rest isn't a number
        int NumberAfter(const std::wstring& stem, std::wstring_view prefix)
        {
            if (!stem.starts_with(prefix) || stem.size() == prefix.size()) return -1;
            int n = 0;
            for (size_t i = prefix.size(); i < stem.size(); ++i)
            {
                if (stem[i] < L'0' || stem[i] > L'9' || n > 1000) return -1;
                n = n * 10 + (stem[i] - L'0');
            }
            return n;
        }

        bool IsDirectX(const std::wstring& stem)
        {
            for (auto prefix : { L"d3dx9_", L"d3dx10", L"d3dx11_", L"xactengine", L"x3daudio1_", L"xapofx1_", L"d3dcsx_" })
                if (stem.starts_with(prefix)) return true;
            int n;
            if ((n = NumberAfter(stem, L"d3dcompiler_")) >= 0) return n <= 43; // 46 and 47 are part of Windows
            if ((n = NumberAfter(stem, L"xaudio2_")) >= 0) return n <= 7;      // 2_8 and 2_9 are part of Windows
            return stem == L"xinput1_1" || stem == L"xinput1_2" || stem == L"xinput1_3";
        }

        Package PackageOf(const std::wstring& dll)
        {
            Package p;
            std::wstring stem = ToLower(dll);
            if (stem.ends_with(L".dll")) stem.resize(stem.size() - 4);
            if (IsDirectX(stem))
            {
                p.kind = Package::Kind::DirectX;
                p.name = L"DirectX End-User Runtime";
                p.button = L"Download DirectX Runtime";
                p.url = L"https://www.microsoft.com/download/details.aspx?id=35";
                return p;
            }
            if (stem == L"ucrtbased")
            {
                p.kind = Package::Kind::VisualCppDebug;
                return p;
            }
            // msvcr100, msvcp140_1, mfc120u, vcruntime140d, ...
            for (auto prefix : { L"vcruntime", L"msvcr", L"msvcp", L"mfcm", L"mfc", L"vcomp", L"atl", L"concrt", L"vccorlib" })
            {
                if (!stem.starts_with(prefix)) continue;
                size_t i = wcslen(prefix), digits = i;
                while (digits < stem.size() && iswdigit(stem[digits])) ++digits;
                if (digits == i) return p; // msvcrt, mfc42 below
                int version = _wtoi(stem.substr(i, digits - i).c_str());
                std::wstring rest = stem.substr(digits);
                if (rest.starts_with(L"u")) rest.erase(0, 1);
                if (size_t underscore = rest.find(L'_'); underscore != std::wstring::npos) rest.resize(underscore);
                if (rest == L"d")
                {
                    p.kind = Package::Kind::VisualCppDebug;
                    return p;
                }
                if (!rest.empty()) return p;
                const wchar_t* year = version == 80    ? L"2005"
                                      : version == 90  ? L"2008"
                                      : version == 100 ? L"2010"
                                      : version == 110 ? L"2012"
                                      : version == 120 ? L"2013"
                                      : version == 140 ? L"2015-2022"
                                                       : nullptr; // msvcp60 and mfc42 are part of Windows, 7.x had no installer
                if (!year) return p;
#ifdef _WIN64
                const wchar_t* arch = L"x64";
#else
                const wchar_t* arch = L"x86";
#endif
                p.kind = Package::Kind::VisualCpp;
                p.name = std::wstring(L"Visual C++ ") + year + L" Redistributable (" + arch + L")";
                p.button = std::wstring(L"Download Visual C++ ") + (version == 140 ? L"" : std::wstring(year) + L" ") + L"Redistributable (" + arch + L")";
                if (version == 140) p.url = std::wstring(L"https://aka.ms/vs/17/release/vc_redist.") + arch + L".exe";
                else if (version == 120) p.url = std::wstring(L"https://aka.ms/highdpimfc2013") + arch + L"enu";
                else p.url = L"https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist";
                return p;
            }
            return p;
        }

        // texts

        std::wstring ErrorText(DWORD error)
        {
            wchar_t* buffer = nullptr;
            DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error,
                                     MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), (LPWSTR)&buffer, 0, nullptr);
            if (!n) n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, (LPWSTR)&buffer, 0, nullptr);
            std::wstring s = n ? Trim(std::wstring(buffer, n)) : std::wstring();
            if (buffer) LocalFree(buffer);
            return s;
        }

        std::wstring Hex(ULONG value)
        {
            wchar_t s[16];
            swprintf_s(s, L"0x%08lX", value);
            return s;
        }

        const wchar_t* GameBits()
        {
            return Bits(kProcessMachine);
        }

        // "a.asi needs b.dll, which needs c.dll", without the period
        std::wstring Needs(const Problem& p)
        {
            std::wstring s = p.runtime ? L"While it starts, " + p.chain[0].name + L" tries to load " + p.chain[1].name : p.chain[0].name + L" needs " + p.chain[1].name;
            for (size_t i = 2; i < p.chain.size(); ++i) s += L", which needs " + p.chain[i].name;
            return s;
        }

        std::wstring ChainText(const Problem& p)
        {
            std::wstring s;
            for (size_t i = 0; i < p.chain.size(); ++i)
            {
                if (i) s += i == 1 && p.runtime ? L" -> (loaded in DllMain) " : i == 1 && p.delay ? L" -> (delay-loaded) " : L" -> ";
                s += p.chain[i].name;
                if (i && !p.chain[i].path.empty()) s += L" (" + p.chain[i].path + L")";
                else if (i == p.chain.size() - 1 && p.cause != Cause::MissingFunction) s += L" (not found)";
            }
            return s;
        }

        std::wstring CauseText(const Problem& p)
        {
            switch (p.cause)
            {
                case Cause::MissingDll: return p.Dll() + L" not found";
                case Cause::Unusable:
                {
                    std::wstring s;
                    for (const auto& c : p.where.unusable) s += (s.empty() ? L"" : L"; ") + c.path + L" is " + Bits(c.machine);
                    return s;
                }
                case Cause::MissingFunction: return p.Dll() + L" (" + p.where.path + L") has no " + p.function + L", needed by " + p.Importer();
            }
            return {};
        }

        LoadReport Report(const Problem& p, const std::wstring& plugin)
        {
            LoadReport r;
            Package package = PackageOf(p.Dll());
            bool download = !package.url.empty();
            const std::wstring& dll = p.Dll();
            switch (p.cause)
            {
                case Cause::MissingDll:
                    r.header = L"Unable to load " + plugin + L": " + dll + L" is missing";
                    r.content = Needs(p);
                    if (package.kind == Package::Kind::VisualCppDebug)
                        r.content += L". " + dll + L" comes only with Visual Studio, because " + p.Importer() + L" is a debug build. Ask its author for a release build.";
                    else if (download)
                        r.content += L", which comes with the " + package.name + L". Install it, then start the game again.";
                    else
                        r.content += L", which isn't part of Windows. It usually comes with the mod that needs it: install all of that mod's files into the game folder.";
                    break;
                case Cause::Unusable:
                {
                    const auto& files = p.where.unusable;
                    bool damaged = std::all_of(files.begin(), files.end(), [](const Candidate& c) { return c.machine == 0; });
                    bool many = files.size() > 1;
                    r.header = L"Unable to load " + plugin + L": " + dll + (damaged ? L" is damaged" : std::wstring(L" is ") + Bits(files.front().machine));
                    r.content = Needs(p) + L". ";
                    if (damaged)
                        r.content += many ? L"These copies of " + dll + L" are damaged or not DLLs:" : L"This copy of " + dll + L" is damaged or not a DLL:";
                    else
                        r.content += (many ? L"These copies of " + dll + L" are the wrong kind:" : L"This copy of " + dll + L" is the wrong kind:");
                    for (const auto& c : files) r.content += L"\n" + c.path + (damaged ? L"" : std::wstring(L" (") + Bits(c.machine) + L")");
                    if (!damaged) r.content += std::wstring(L"\nThis game is ") + GameBits() + L", so Windows can't use " + (many ? L"them." : L"it.");
                    r.content += L"\n\n";
                    if (download)
                        r.content += (many ? L"Delete them, then install the " : L"Delete it, then install the ") + package.name + L" again.";
                    else
                        r.content += std::wstring(many ? L"Replace them with the " : L"Replace it with the ") + (damaged ? L"" : GameBits() + std::wstring(L" ")) + L"version from the mod that needs it.";
                    r.actions.push_back({ ui::ErrorAction::Kind::ShowFile, L"Show file", files.front().path });
                    break;
                }
                case Cause::MissingFunction:
                {
                    bool windows = p.where.system && package.kind == Package::Kind::None;
                    r.header = L"Unable to load " + plugin + L": " + (windows ? L"needs a newer version of Windows" : dll + L" is too old");
                    if (p.chain.size() > 2 || p.runtime) r.content = Needs(p) + L". ";
                    r.content += p.where.path + L" doesn't have " + p.function + L", which " + p.Importer() + L" needs. ";
                    if (windows)
                        r.content += dll + L" is part of Windows: " + p.Importer() + L" was made for a newer version of Windows.";
                    else if (download && !p.where.system)
                        r.content += L"It's an old copy: delete it so that Windows uses its own, and install the latest " + package.name + L".";
                    else if (download)
                        r.content += L"Install the latest " + package.name + L", then start the game again.";
                    else
                        r.content += L"It's too old, or a different version than " + p.Importer() + L" was made for. Update " + dll + L" to the version that " + p.Importer() +
                                     L" needs.";
                    if (!windows) r.actions.push_back({ ui::ErrorAction::Kind::ShowFile, L"Show file", p.where.path });
                    break;
                }
            }
            if (download) r.actions.insert(r.actions.begin(), { ui::ErrorAction::Kind::OpenUrl, package.button, package.url });
            return r;
        }

        bool SmartAppControlOn()
        {
            DWORD state = 0, size = sizeof(state);
            return RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\CI\\Policy", L"VerifiedAndReputablePolicyState", RRF_RT_REG_DWORD, nullptr, &state,
                                &size) == ERROR_SUCCESS &&
                   state != 0;
        }

        bool Downloaded(const std::wstring& path)
        {
            return GetFileAttributesW((path + L":Zone.Identifier").c_str()) != INVALID_FILE_ATTRIBUTES;
        }

        // the file itself was blocked, not one of its DLLs
        bool PolicyReport(DWORD error, const std::wstring& path, const std::wstring& plugin, LoadReport& r)
        {
            std::wstring unblock = Downloaded(path) ? L"\n\nIf you downloaded it, also open the file's Properties and select Unblock." : L"";
            if (error >= ERROR_SYSTEM_INTEGRITY_ROLLBACK_DETECTED && error <= 4599) // code integrity
            {
                if (SmartAppControlOn())
                {
                    r.header = L"Unable to load " + plugin + L": blocked by Smart App Control";
                    r.content = L"Smart App Control blocked " + plugin + L" or a DLL it needs, because the file isn't signed or isn't known to Microsoft. " +
                                L"It can't make an exception for one file: to use this plugin, turn off Smart App Control in Windows Security > App & browser control.";
                }
                else
                {
                    r.header = L"Unable to load " + plugin + L": blocked by Windows";
                    r.content = L"An application control policy on this PC blocked " + plugin + L" or a DLL it needs. The PC's administrator has to allow the file.";
                }
                r.content += unblock;
            }
            else if (error == ERROR_ACCESS_DISABLED_BY_POLICY || error == ERROR_ACCESS_DISABLED_NO_SAFER_UI_BY_POLICY)
            {
                r.header = L"Unable to load " + plugin + L": blocked by a policy";
                r.content = L"A software restriction policy on this PC blocked " + plugin + L" or a DLL it needs. The PC's administrator has to allow the file." + unblock;
            }
            else if (error == ERROR_VIRUS_INFECTED || error == ERROR_VIRUS_DELETED)
            {
                r.header = L"Unable to load " + plugin + L": blocked by antivirus";
                r.content = L"Your antivirus reported " + plugin + L" as a threat and blocked it. If you trust the file, restore it and allow it in your antivirus " +
                            L"(Windows Security: Virus & threat protection > Protection history).";
            }
            else
                return false;
            r.actions.push_back({ ui::ErrorAction::Kind::ShowFile, L"Show file", path });
            return true;
        }

        // The plugin's manifest names a side-by-side assembly that isn't installed, usually the Visual C++ 2005 or 2008 runtime.
        bool SideBySideReport(const std::wstring& path, const std::wstring& plugin, LoadReport& r)
        {
            std::string manifest;
            if (HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE))
            {
                for (auto id : { 2, 1 })
                    if (HRSRC res = FindResourceW(m, MAKEINTRESOURCEW(id), RT_MANIFEST))
                        if (HGLOBAL data = LoadResource(m, res))
                        {
                            manifest.assign((const char*)LockResource(data), SizeofResource(m, res));
                            break;
                        }
                FreeLibrary(m);
            }
            std::transform(manifest.begin(), manifest.end(), manifest.begin(), [](char c) { return (char)tolower((unsigned char)c); });
            const wchar_t* dll = manifest.find("microsoft.vc90.") != std::string::npos ? L"msvcr90.dll" : manifest.find("microsoft.vc80.") != std::string::npos ? L"msvcr80.dll" : nullptr;
            if (!dll) return false;
            Package package = PackageOf(dll);
            r.header = L"Unable to load " + plugin + L": the Visual C++ runtime is missing";
            r.content = plugin + L" needs the " + package.name + L". Install it, then start the game again.";
            r.actions.push_back({ ui::ErrorAction::Kind::OpenUrl, package.button, package.url });
            return true;
        }

        const Problem* Pick(const std::vector<Problem>& problems, std::initializer_list<Cause> causes, bool delay, bool runtime)
        {
            for (Cause c : causes)
                for (const auto& p : problems)
                    if (p.cause == c && p.delay == delay && p.runtime == runtime) return &p;
            return nullptr;
        }
    }

    void LoadWatch::Enable()
    {
        void** slot = KernelBaseLdrLoadDllSlot();
        if (!slot || g_watchSlot || *slot == (void*)WatchLdrLoadDll) return;
        // the previous value stays valid for calls still inside WatchLdrLoadDll after Disable
        oLdrLoadDll = (LdrLoadDllFn)*slot;
        if (pe::WritePointer(slot, (void*)WatchLdrLoadDll) == (void*)oLdrLoadDll && *slot == (void*)WatchLdrLoadDll) g_watchSlot = slot;
    }

    void LoadWatch::Disable()
    {
        // something else replaced it meanwhile: WatchLdrLoadDll stays in that chain for good
        if (!g_watchSlot || *g_watchSlot != (void*)WatchLdrLoadDll) return;
        pe::WritePointer(g_watchSlot, (void*)oLdrLoadDll);
        g_watchSlot = nullptr;
    }

    LoadWatch::LoadWatch()
    {
        g_watchFailures.clear();
        g_watchDepth = 0;
        g_watchThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    }

    LoadWatch::~LoadWatch()
    {
        g_watchThread.store(0, std::memory_order_relaxed);
        g_watchFailures.clear();
    }

    std::vector<FailedLoad> LoadWatch::Failures() const
    {
        return g_watchFailures;
    }

    SearchPaths SearchPaths::ForPlugin(const std::wstring& pluginDir)
    {
        SearchPaths s;
        auto add = [&](std::wstring dir) {
            if (dir.empty()) return;
            if (dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
            if (std::none_of(s.dirs.begin(), s.dirs.end(), [&](const std::wstring& d) { return IEquals(d, dir); })) s.dirs.push_back(dir);
        };
        wchar_t buffer[MAX_PATH];
        std::wstring windows = GetWindowsDirectoryW(buffer, MAX_PATH) ? buffer : L"";
        if (!windows.empty() && windows.back() != L'\\') windows += L'\\';
        // a 32-bit game on 64-bit Windows gets its system DLLs from SysWOW64: name that folder, not System32
        std::wstring system = SystemDirectory();
#ifndef _WIN64
        BOOL wow64 = FALSE;
        if (IsWow64Process(GetCurrentProcess(), &wow64) && wow64)
            if (UINT length = GetSystemWow64DirectoryW(buffer, MAX_PATH); length && length < MAX_PATH) system = std::wstring(buffer) + L"\\";
#endif
        // SetDllDirectory puts its folder second and drops the current directory
        DWORD n = GetDllDirectoryW(MAX_PATH, buffer);
        std::wstring dllDir = n && n < MAX_PATH ? std::wstring(buffer) : std::wstring();
        add(Self().exeDir);
        add(dllDir);
        add(system);
        add(windows);
        if (dllDir.empty()) add(pluginDir);
        s.fixedDirs = s.dirs.size();
        n = GetEnvironmentVariableW(L"PATH", nullptr, 0);
        std::wstring path(n, L'\0');
        if (n && GetEnvironmentVariableW(L"PATH", path.data(), n) < n)
        {
            path.resize(wcslen(path.c_str()));
            for (const auto& dir : SplitList(path, L';')) add(dir);
        }
        s.system = { system };
        if (!IEquals(system, SystemDirectory())) s.system.push_back(SystemDirectory()); // where loaded system modules say they are
        if (!windows.empty()) s.system.push_back(windows);
        return s;
    }

    LoadReport ExplainLoadFailure(const std::wstring& path, DWORD error, const std::vector<FailedLoad>& runtimeFailures, const SearchPaths& search)
    {
        LoadReport report;
        std::wstring plugin = FileNameOf(path);
        PeFile pe(path);

        // a plugin for the other architecture or no DLL at all: skipped without a word
        if (error == ERROR_BAD_EXE_FORMAT && pe.Machine() != kProcessMachine)
        {
            report.show = false;
            return report;
        }

        Resolver resolver(search, path);
        Analysis analysis(resolver);
        if (pe.Valid())
        {
            analysis.Walk(pe, { { plugin, path } }, 0, true);
            for (const auto& f : runtimeFailures) analysis.CheckDll(f.name, {}, { { plugin, path } }, 0, false, true);
        }

        const Problem* problem = nullptr;
        switch (error)
        {
            case ERROR_MOD_NOT_FOUND:
                problem = Pick(analysis.problems, { Cause::MissingDll, Cause::Unusable, Cause::MissingFunction }, false, false);
                if (!problem) problem = Pick(analysis.problems, { Cause::MissingDll, Cause::Unusable, Cause::MissingFunction }, false, true);
                break;
            case ERROR_PROC_NOT_FOUND:
                problem = Pick(analysis.problems, { Cause::MissingFunction }, false, false);
                if (!problem) problem = Pick(analysis.problems, { Cause::MissingFunction, Cause::MissingDll, Cause::Unusable }, false, true);
                break;
            case ERROR_BAD_EXE_FORMAT:
                problem = Pick(analysis.problems, { Cause::Unusable }, false, false);
                if (!problem) problem = Pick(analysis.problems, { Cause::Unusable, Cause::MissingDll, Cause::MissingFunction }, false, true);
                break;
            case ERROR_DLL_INIT_FAILED: // DllMain returned FALSE: worth a word only if a DLL it loaded is missing
                problem = Pick(analysis.problems, { Cause::MissingDll, Cause::Unusable, Cause::MissingFunction }, false, true);
                if (!problem)
                {
                    report.show = false;
                    return report;
                }
                break;
            default: break;
        }
        // a delay-loaded DLL fails only when it's used, so it comes last
        if (!problem && (error == ERROR_MOD_NOT_FOUND || error == ERROR_PROC_NOT_FOUND))
            problem = Pick(analysis.problems, { Cause::MissingDll, Cause::Unusable, Cause::MissingFunction }, true, false);

        if (problem)
            report = Report(*problem, plugin);
        else if (!PolicyReport(error, path, plugin, report) && !(error == ERROR_SXS_CANT_GEN_ACTCTX && SideBySideReport(path, plugin, report)))
        {
            report.header = L"Unable to load " + plugin + L". Error: " + std::to_wstring(error);
            if (error == ERROR_MOD_NOT_FOUND)
                report.content = L"This ASI file requires a dependency that is missing from your system. To identify the missing dependency, download and run "
                                 L"the free, open-source app, <a href=\"https://github.com/lucasg/Dependencies/releases/latest\">Dependencies</a>.";
            std::wstring failed;
            for (const auto& f : runtimeFailures) failed += (failed.empty() ? L"" : L", ") + f.name;
            if (!failed.empty()) report.content += (report.content.empty() ? L"" : L"\n\n") + plugin + L" couldn't load " + failed + L" while it started.";
        }
        if (!report.content.empty()) report.content += L"\n\n";
        report.content += L"Error " + std::to_wstring(error);

        // Copy details and the log
        std::wstring& d = report.details;
        d = L"ASI Loader: unable to load " + path + L"\r\n";
        d += L"Error " + std::to_wstring(error) + L": " + ErrorText(error) + L"\r\n";
        d += L"Game: " + Self().exePath + L" (" + GameBits() + L")\r\n";
        d += std::wstring(L"Plugin: ") + (pe.Opened() ? Bits(pe.Machine()) : L"can't be read") + L"\r\n";
        if (problem)
        {
            d += L"Cause: " + CauseText(*problem) + L"\r\n";
            d += L"Chain: " + ChainText(*problem) + L"\r\n";
        }
        for (const auto& p : analysis.problems)
            if (&p != problem) d += L"Also: " + CauseText(p) + L" [" + ChainText(p) + L"]\r\n";
        for (const auto& f : runtimeFailures) d += L"Failed to load while starting: " + f.name + L" (" + Hex((ULONG)f.status) + L")\r\n";
        d += L"Search order:";
        for (size_t i = 0; i < search.dirs.size() && i < search.fixedDirs; ++i) d += L"\r\n  " + search.dirs[i];
        if (search.dirs.size() > search.fixedDirs) d += L"\r\n  and the " + std::to_wstring(search.dirs.size() - search.fixedDirs) + L" folders in PATH";
        report.actions.push_back({ ui::ErrorAction::Kind::CopyText, L"Copy details", d });
        return report;
    }
}
