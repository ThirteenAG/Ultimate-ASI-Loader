// This exact translation unit is compiled by MSVC and cxxsnippets.
#include <cstdint>
extern "C"
{
    int corpus_integer(int a, int b)
    {
        return ((a + b) * 3 - (a - b) * 2) ^ (a & b);
    }
    int corpus_control(int n)
    {
        int result = 0;
        for (int i = 0; i < n; ++i)
        {
            switch (i % 4)
            {
            case 0:
                result += i;
                break;
            case 1:
                result -= 2;
                break;
            default:
                result += 3;
            }
            if (i == 9)
                break;
        }
        return result;
    }
    uint64_t corpus_wide(uint64_t a, uint64_t b)
    {
        return (a * b + 123) / ((b & 15) + 1) ^ (a >> 9);
    }
    double corpus_float(double a, double b)
    {
        return (a + b) * 2.25 - a / (b + 1.0);
    }
    int corpus_array(int x)
    {
        int values[5] = {2, 3, 5, 7, 11};
        int *p = values;
        int total = 0;
        for (int i = 0; i < 5; ++i)
            total += *(p + i);
        return total + values[x % 5];
    }
}

// Language cases. Each section below, from one `// case <name>` line to the next, is compiled by
// cxxsnippets on its own; its function <name> must return the same value as the MSVC build.
#ifndef CASE
#define CASE extern "C" __declspec(dllexport)
#endif

// case reference_casts
CASE long long reference_casts()
{
    int i = 0x3f800000;
    float f = reinterpret_cast<float &>(i);
    unsigned int u = (unsigned int &)f;
    long long result = (f == 1.0f) + (u == 0x3f800000) * 10;
    reinterpret_cast<int &>(f) = 0x40000000;
    return result + (int)f * 100;
}

// case reference_returns
#include <cstdint>
namespace returns
{
struct Point
{
    int x;
    int y;
};
float speed = 1.5f;
double ratio = 2.5;
uint64_t wide = 0x1122334455667788ULL;
signed char small_value = -3;
int numbers[3] = {1, 2, 3};
Point point = {3, 4};
float &Speed()
{
    return speed;
}
double &Ratio()
{
    return ratio;
}
uint64_t &Wide()
{
    return wide;
}
signed char &Small()
{
    return small_value;
}
Point &GetPoint()
{
    return point;
}
int &Number(int i)
{
    return numbers[i];
}
int &Forward(int i)
{
    return Number(i);
}
const int &Constant()
{
    return numbers[2];
}
} // namespace returns
CASE long long reference_returns()
{
    using namespace returns;
    float s = Speed();
    double r = Ratio();
    uint64_t w = Wide();
    int c = Small();
    long long result = (s == 1.5f) + (r == 2.5) * 2 + (w == 0x1122334455667788ULL) * 4 + (c == -3) * 8;
    Speed() = 4.0f;
    Speed() += 0.5f;
    ++Number(1);
    int &first = Forward(0);
    first = 9;
    auto copy = Number(0);
    copy = 1;
    auto &alias = Number(2);
    alias += Constant();
    GetPoint().x += 10;
    Point other = GetPoint();
    result += (speed == 4.5f) * 16 + (numbers[0] == 9) * 32 + (numbers[1] == 3) * 64 + (numbers[2] == 6) * 128;
    result += (other.x == 13 && other.y == 4) * 256 + (sizeof(Small()) == 1) * 512;
    return result;
}

// case reference_arguments
#include <cstdio>
namespace arguments
{
int count = 5;
float speed = 2.5f;
int &Count()
{
    return count;
}
float &Speed()
{
    return speed;
}
void Increment(int &value)
{
    ++value;
}
typedef int (*Fn)(int);
int Twice(int x)
{
    return x * 2;
}
Fn current = Twice;
Fn &Current()
{
    return current;
}
} // namespace arguments
CASE long long reference_arguments()
{
    using namespace arguments;
    Increment(Count());
    float one = 1.0f;
    Increment(reinterpret_cast<int &>(one));
    char text[32];
    snprintf(text, sizeof(text), "%.1f", Speed());
    void *address = (void *)Twice;
    return count + (one > 1.0f) * 10 + (text[0] == '2' && text[2] == '5') * 100 + ((Fn &)address)(3) * 1000 +
           Current()(4) * 100000;
}

// case nested_aggregates
#include <windows.h>
namespace aggregates
{
struct Vec
{
    float x, y, z;
};
struct Named
{
    char name[16];
    int id;
};
struct Box
{
    Vec min, max;
    Named label;
    int grid[2][3];
};
int Dirty()
{
    char bytes[900];
    for (int i = 0; i < 900; ++i)
        bytes[i] = 85;
    return bytes[3];
}
int Lists()
{
    MSG msg{};
    Vec v[4] = {};
    Vec w[3] = {{1, 2, 3}, {4}};
    int a[2][3] = {{1, 2, 3}};
    Named n = {"abc"};
    Box box = {{1, 2, 3}, {4}, {"box", 7}, {{1}, {2, 3}}};
    int sum = (int)msg.pt.x + (int)msg.pt.y + (int)msg.message;
    for (int i = 0; i < 4; ++i)
        sum += (int)v[i].x + (int)v[i].y + (int)v[i].z;
    for (int i = 0; i < 3; ++i)
        sum += (int)(w[i].x * 1 + w[i].y * 2 + w[i].z * 3) + a[0][i] * 100 + a[1][i];
    for (int i = 0; i < 16; ++i)
        sum += n.name[i] + box.label.name[i];
    for (int i = 0; i < 6; ++i)
        sum += box.grid[i / 3][i % 3] * (i + 1) * 1000;
    return sum + n.id + box.label.id + (int)(box.max.x + box.max.y + box.max.z + box.min.z);
}
} // namespace aggregates
CASE long long nested_aggregates()
{
    MSG msg; // only has to compile and run
    msg.message = 7;
    aggregates::Named named;
    named.id = 5;
    return aggregates::Dirty() * 10000000LL + aggregates::Lists() + msg.message + named.id;
}

// case nested_structs
#include <windows.h>
CASE long long nested_structs()
{
    MSG msg{};
    POINT points[4] = {{1, 2}, {3}};
    return msg.pt.x + points[1].y + points[3].x + points[0].y * 10 + points[1].x * 100;
}

// case default_members
namespace defaults
{
struct Inner
{
    int a = 5;
    int b[2] = {1};
};
struct Outer
{
    Inner one;
    Inner list[2];
    char text[4] = "xy";
    int last = 9;
};
int Sum(Outer &o)
{
    return o.one.a + o.one.b[0] + o.one.b[1] + o.list[1].a * 10 + o.list[1].b[0] * 100 + o.text[1] + o.text[3] + o.last * 1000;
}
int Dirty()
{
    char bytes[600];
    for (int i = 0; i < 600; ++i)
        bytes[i] = 85;
    return bytes[3];
}
int Use()
{
    Outer o;
    Outer more[2];
    Outer listed{};
    Outer partial = {{7}};
    Inner inner[3];
    return Sum(o) + Sum(more[1]) * 3 + Sum(listed) * 5 + Sum(partial) * 7 + inner[2].a + inner[2].b[0] * 11;
}
} // namespace defaults
CASE long long default_members()
{
    return defaults::Dirty() + defaults::Use();
}

// case evaluation_order
namespace order
{
int n = 1;
int count = 0;
int table[4];
int Next()
{
    n = 5;
    return 1;
}
int Add()
{
    return ++count;
}
long long wide = 1;
long long Wide()
{
    wide = 1000000000000LL;
    return 2;
}
float f = 1;
int Float()
{
    f = 2.5f;
    return 2;
}
int data[5] = {1, 2, 3, 4, 5};
int *p = data;
int Pointer()
{
    p = data + 2;
    return 1;
}
} // namespace order
CASE long long evaluation_order()
{
    using namespace order;
    n += Next();
    table[count] = Add();
    table[count] += Add() * 10;
    wide *= Wide();
    f *= Float();
    p += Pointer();
    return n + table[0] * 10 + table[1] * 100 + table[2] * 10000 + (wide == 2000000000000LL) * 10000000 + (f == 5.0f) * 20000000 +
           *p * 100000000LL;
}

// case nested_subscripts
CASE long long nested_subscripts()
{
    int a[3] = {10, 20, 30};
    int b[3] = {2, 0, 1};
    int bounds[sizeof(a[b[0]])] = {7};
    a[b[b[1]]] = 5;
    return a[b[0]] + a[b[b[2]]] * 100 + bounds[0] * 10000;
}

// case macro_rescan
#define CAPACITY 4
#define PAD(x) ((x) + CAPACITY)
#define PADDED(x) PAD(x) * PAD(CAPACITY)
int RECURSIVE = 100;
#define RECURSIVE RECURSIVE + CAPACITY
CASE long long macro_rescan()
{
    return PAD(CAPACITY) + PAD(PAD(CAPACITY)) * 100 + PADDED(CAPACITY) * 10000 + (RECURSIVE) * 1000000;
}
#undef CAPACITY
#undef PAD
#undef PADDED
#undef RECURSIVE

// case macro_literals
#define WIDE(x) L##x
#define TEXT_OF(x) #x
CASE long long macro_literals()
{
    wchar_t const *wide = WIDE("abc");
    char const *text = TEXT_OF("a\n" 'b' L"c");
    long long sum = 0;
    for (int i = 0; text[i]; ++i)
        sum = sum * 3 + text[i];
    return sum * 1000 + wide[2] + WIDE('d');
}
#undef WIDE
#undef TEXT_OF

// case macro_empty_arguments
#include <cstdio>
#define FORMAT(buffer, text, ...) snprintf(buffer, sizeof(buffer), text, ##__VA_ARGS__)
CASE long long macro_empty_arguments()
{
    char plain[16], formatted[16];
    int length = FORMAT(plain, "xyz");
    FORMAT(formatted, "%d-%d", 12, 3);
    return length * 1000000 + plain[2] * 1000 + formatted[3] + formatted[1];
}
#undef FORMAT

// case skipped_text
#if 0
don't look at @this, the 3rd "one \q
#endif
CASE long long skipped_text()
{
    return 1;
}

// case listed_callbacks
namespace callbacks
{
struct Entry
{
    int id;
    int(__stdcall *call)(int, int);
    float scale;
};
} // namespace callbacks
CASE long long listed_callbacks()
{
    using namespace callbacks;
    int(__stdcall *table[2])(int, int) = {[](int a, int b) { return a * 10 + b; }, [](int a, int b) { return a - b; }};
    Entry entry = {1, [](int a, int b) { return a + b; }, 2};
    Entry entries[2] = {{1, [](int a, int b) { return a * b; }, 3}, {2}};
    int narrow[2] = {3, (int)2.75};
    double wide[2] = {1, 0.5f};
    return 1000 + table[0](4, 2) * (100 + table[1](7, 2)) + entry.call(30, 4) * 100000 + entries[0].call(3, 4) * 10000000LL +
           (int)(entry.scale + entries[0].scale) + entries[1].id + narrow[0] + narrow[1] + (int)((wide[0] + wide[1]) * 2);
}

// case array_tails
namespace tails
{
int Dirty()
{
    char bytes[400];
    for (int i = 0; i < 400; ++i)
        bytes[i] = 85;
    return bytes[3];
}
int Sum()
{
    char text[16] = "ab";
    wchar_t wide[8] = L"a";
    int numbers[6] = {1, 2};
    int sum = 0;
    for (int i = 0; i < 16; ++i)
        sum += text[i];
    for (int i = 0; i < 8; ++i)
        sum += wide[i] * 2;
    for (int i = 0; i < 6; ++i)
        sum += numbers[i] * 1000;
    return sum;
}
} // namespace tails
CASE long long array_tails()
{
    return tails::Dirty() + tails::Sum();
}

// case hex_literals
CASE long long hex_literals()
{
    long long top = 0xFF00000000000000 >> 56;
    return top + (0xFFFFFFFFFFFFFFFF > 1) * 1000 + (0x8000000000000000LL > 0) * 2000 + (0x7FFFFFFFFFFFFFFF > 1) * 4000 +
           (0xFFFFFFFF > 1) * 8000 + (0b11 << 1) * 10000;
}

// case wide_literals
#include <cstdint>
CASE long long wide_literals()
{
    char const *odd = "ab";
    wchar_t const *wide = L"xy";
    char const *more = "c";
    char const *last = "def";
    wchar_t const *again = L"z";
    return ((uintptr_t)wide & 1) + ((uintptr_t)again & 1) * 10 + odd[0] * 100 + more[0] * 1000 + last[0] * 10000 + wide[1] * 100000LL + again[0];
}

// case constant_evaluation
namespace constants
{
constexpr int Same(int a)
{
    return a;
}
constexpr int Sum(int n)
{
    int s = 1;
    s += Same(n);
    for (int i = 0; i < 3; ++i)
        s *= Same(2);
    return s;
}
static_assert(Sum(3) == 32);
} // namespace constants
CASE long long constant_evaluation()
{
    int a[constants::Sum(1)] = {};
    return sizeof(a);
}

// case block_extern
int block_extern_value = 7;
CASE long long block_extern()
{
    extern int block_extern_value;
    block_extern_value += 3;
    return block_extern_value;
}

// case member_overloads
namespace members
{
struct Node
{
    Node *next;
    int links;
    void Link()
    {
        ++links;
    }
    void Link(Node *other)
    {
        next = other;
        links += 10;
    }
};
} // namespace members
CASE long long member_overloads()
{
    members::Node a{}, b{};
    a.Link();
    a.Link(&b);
    b.Link();
    return a.links * 100 + a.next->links;
}

// case narrow_switch
namespace narrow
{
enum Small : unsigned char
{
    First = 1,
    Last = 255
};
int Select(char c)
{
    switch (c)
    {
    case 200:
        return 1;
    case -56:
        return 2;
    case 'a':
        return 3;
    default:
        return 4;
    }
}
int Wide(unsigned short v)
{
    switch (v)
    {
    case 65535:
        return 5;
    case -1:
        return 6;
    }
    return 7;
}
int Enum(Small s)
{
    switch (s)
    {
    case First:
        return 1;
    case Last:
        return 2;
    }
    return 3;
}
} // namespace narrow
CASE long long narrow_switch()
{
    return narrow::Select((char)200) + narrow::Select('a') * 10 + narrow::Select('b') * 100 + narrow::Wide((unsigned short)65535) * 1000 +
           narrow::Enum(narrow::Last) * 10000;
}
