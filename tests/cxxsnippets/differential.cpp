#include "cxxsnippets.hpp"
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <sstream>
extern "C"
{
    int corpus_integer(int, int);
    int corpus_control(int);
    uint64_t corpus_wide(uint64_t, uint64_t);
    double corpus_float(double, double);
    int corpus_array(int);
}
namespace
{
struct Section
{
    std::string name; // empty for the functions compared over many inputs
    std::string text;
};
std::vector<Section> Sections()
{
    std::ifstream file(std::string(CXXSNIPPETS_TEST_ROOT) + "/corpus.cpp");
    std::vector<Section> sections(1);
    std::string line, blank;
    while (std::getline(file, line))
    {
        const std::string marker = "// case ";
        if (line.rfind(marker, 0) == 0)
            sections.push_back({line.substr(marker.size()), blank}); // keeps the line numbers of the file
        blank += '\n';
        sections.back().text += line + '\n';
    }
    return sections;
}
std::unique_ptr<cxxsnippets::Module> CompileSection(const Section &section)
{
    cxxsnippets::Options options;
    options.defines = {{"CASE", "extern \"C\""}};
    std::vector<cxxsnippets::Diagnostic> errors;
    auto m = cxxsnippets::Compile(section.text, std::string(CXXSNIPPETS_TEST_ROOT) + "/corpus.cpp", options, errors);
    for (auto &e : errors)
        std::fprintf(stderr, "%s\n", e.ToString().c_str());
    return m;
}
bool Compare(const Section &section)
{
    auto native = (long long (*)())GetProcAddress(GetModuleHandleA(nullptr), section.name.c_str());
    auto m = CompileSection(section);
    auto snippet = m ? (long long (*)())m->Find(section.name) : nullptr;
    if (!native || !snippet)
        return false;
    long long expected = native(), actual = snippet();
    if (expected != actual)
        std::fprintf(stderr, "MSVC returns %lld, the snippet %lld\n", expected, actual);
    return expected == actual;
}
// A crash in the compiler or in the compiled code fails that case only.
bool CompareGuarded(const Section &section)
{
    __try
    {
        return Compare(section);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        std::fprintf(stderr, "exception 0x%08lX\n", GetExceptionCode());
        return false;
    }
}
} // namespace
// Returns the number of cases. With a name, only that one is run.
int LanguageCases(const std::string &only)
{
    int count = 0, failed = 0;
    for (auto &section : Sections())
    {
        if (section.name.empty() || (!only.empty() && section.name != only))
            continue;
        ++count;
        if (!CompareGuarded(section))
        {
            std::fprintf(stderr, "FAIL: language case %s\n", section.name.c_str());
            ++failed;
        }
    }
    if (failed)
        std::exit(1);
    std::printf("PASS: %d language cases compared with MSVC\n", count);
    return count;
}
void Differential()
{
    auto m = CompileSection(Sections().front());
    if (!m)
        std::exit(1);
    auto integer = (int (*)(int, int))m->Find("corpus_integer");
    auto control = (int (*)(int))m->Find("corpus_control");
    auto wide = (uint64_t (*)(uint64_t, uint64_t))m->Find("corpus_wide");
    auto floating = (double (*)(double, double))m->Find("corpus_float");
    auto array = (int (*)(int))m->Find("corpus_array");
    if (!integer || !control || !wide || !floating || !array)
        std::exit(1);
    uint64_t seed = 1234567;
    int checks = 0;
    for (int i = 0; i < 1000; ++i)
    {
        seed = seed * 6364136223846793005ULL + 1;
        int a = (int)(seed % 2000) - 1000, b = (int)((seed >> 32) % 2000) - 1000;
        bool ok = integer(a, b) == corpus_integer(a, b) && control(i % 30) == corpus_control(i % 30) &&
                  wide(seed, seed >> 19) == corpus_wide(seed, seed >> 19) &&
                  std::abs(floating(a, b + 1001.0) - corpus_float(a, b + 1001.0)) < 1e-9 && array(i) == corpus_array(i);
        if (!ok)
        {
            std::fprintf(stderr, "FAIL: differential input %d\n", i);
            std::exit(1);
        }
        checks += 5;
    }
    std::printf("PASS: %d MSVC differential comparisons\n", checks);
}
