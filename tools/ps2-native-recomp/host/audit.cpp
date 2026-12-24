// THE CONSOLE AUDIT (H151; the lead, 2026-12-15: "make a debug package that tells us what the function actually is ... auditing
// what the PS5 does differently"): a fixed list of the library calls our native code makes, every answer written as text (the
// bits in hex). The title "NFSHP2 Audit" runs it on the console (NFS_AUDIT=1 in its launch.ini: no game), the PC with
// NFS_AUDIT=<file> ps2run; scripts/audit_compare.py lists what answers differently. A line: <group> <number> <input> <answer>.
// The inputs are made with whole numbers and exact float steps only, so they are the same on both machines ("input" lines of
// the maths groups show it).

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <locale>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace native::exact {
void write_table(const char *path) __attribute__((weak));
}

namespace {
std::FILE *g_out;
std::uint32_t bits(float x) { std::uint32_t u; std::memcpy(&u, &x, 4); return u; }
std::uint64_t bits(double x) { std::uint64_t u; std::memcpy(&u, &x, 8); return u; }
float from_bits(std::uint32_t u) { float x; std::memcpy(&x, &u, 4); return x; }
std::uint32_t g_seed;
std::uint32_t next() { return g_seed = g_seed * 1664525u + 1013904223u; }

// 4096 inputs: the corners, steps over the game's ranges, then any float at all
const std::vector<float> &inputs() {
    static const std::vector<float> all = [] {
        std::vector<float> v;
        for (const std::uint32_t u : {0u, 0x80000000u, 1u, 0x80000001u, 0x007FFFFFu, 0x00800000u, 0x3F800000u, 0xBF800000u, 0x3F7FFFFFu, 0x3F800001u, 0x7F7FFFFFu, 0xFF7FFFFFu,
                                       0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x40490FDBu, 0x3FC90FDBu, 0xC0490FDBu, 0x402DF854u, 0x4B000000u, 0x4B800000u, 0x3F000000u, 0x3EFFFFFFu})
            v.push_back(from_bits(u));
        for (const float n : {0.5f, 1.5f, 2.5f, 3.5f, -0.5f, -1.5f, -2.5f, 1e5f, -1e5f, 8388607.5f}) v.push_back(n);
        for (int i = -700; i < 700; ++i) v.push_back(static_cast<float>(i) / 512.0f);   // -1.4 .. 1.4: asin, acos
        for (int i = -700; i < 700; ++i) v.push_back(static_cast<float>(i) / 64.0f);    // angles, about +-11
        for (int i = -300; i < 300; ++i) v.push_back(static_cast<float>(i) * 7.25f);    // the map's metres
        g_seed = 12345;
        while (v.size() < 4096) v.push_back(from_bits(next()));
        return v;
    }();
    return all;
}
template <class T> void answer(const char *group, std::size_t i, float x, T y) {
    if (y != y) std::fprintf(g_out, "%s %zu %08x nan\n", group, i, bits(x));  // (any not-a-number is one answer)
    else if constexpr (sizeof(T) == 4) std::fprintf(g_out, "%s %zu %08x %08x\n", group, i, bits(x), bits(static_cast<float>(y)));
    else std::fprintf(g_out, "%s %zu %08x %016llx\n", group, i, bits(x), static_cast<unsigned long long>(bits(static_cast<double>(y))));
}
template <class F> void one(const char *name, F f) {  // f(float) and f(double): the library's own calls
    const auto &v = inputs();
    for (std::size_t i = 0; i < v.size(); ++i) {
        volatile float x = v[i];
        answer((std::string(name) + "f").c_str(), i, x, f(static_cast<float>(x)));
        answer(name, i, x, f(static_cast<double>(x)));
    }
}
template <class F> void two(const char *name, F f) {
    const auto &v = inputs();
    for (std::size_t i = 0; i < v.size(); ++i) {
        volatile float x = v[i], y = v[(i * 1237 + 41) % v.size()];
        answer((std::string(name) + "f").c_str(), i, x, f(static_cast<float>(x), static_cast<float>(y)));
        answer(name, i, x, f(static_cast<double>(x), static_cast<double>(y)));
    }
}

std::vector<std::string> numbers(const char *data) {
    std::vector<std::string> v = {"0", "-0", "1", "0.1", "0.3", "1e-45", "1.17549435e-38", "3.4028235e38", "3.5e38", "16777217", "0.1e1", ".5", "5.", "+2.5", " 7.25", "1.00000005960464477539",
                                  "1.000000059604644775390625", "1.00000017881393432617187499", "8388609.5", "9007199254740993", "inf", "nan", "0x1.8p1", "1e", "1.5abc", "", "abc", "1,5"};
    if (data)  // (the numbers of our own data files, as the game port reads them)
        for (const char *file : {"/tuning/gt_fit.txt", "/tuning/tweak_watch.txt", "/event_editor/championship.txt"}) {
            std::ifstream in(std::string(data) + file);
            std::string word;
            for (int n = 0; n < 300 && in >> word;)
                if (word.find_first_of("0123456789") != std::string::npos && word.find_first_not_of("+-.0123456789e") == std::string::npos) v.push_back(word), ++n;
        }
    g_seed = 777;
    while (v.size() < 2000) {
        char t[64];
        const unsigned whole = next() >> (8 + next() % 24), part = next() % 1000000u, how = next() % 4;
        if (how == 3) std::snprintf(t, sizeof t, "%s%u.%06ue%d", next() & 64 ? "-" : "", whole % 10, part, static_cast<int>(next() % 70) - 40);
        else std::snprintf(t, sizeof t, "%s%u.%0*u", next() & 64 ? "-" : "", whole, static_cast<int>(how * 2 + 2), how == 0 ? part % 100 : how == 1 ? part % 10000 : part);
        v.push_back(t);
    }
    return v;
}
void parsing(const char *data) {
    const auto v = numbers(data);
    for (std::size_t i = 0; i < v.size(); ++i) {
        const char *s = v[i].c_str();
        std::string quoted = "\"" + v[i] + "\"";
        for (char &c : quoted) if (c == ' ') c = '_';
        const auto put = [&](const char *name, std::uint64_t b, int more) { std::fprintf(g_out, "%s %zu %s %llx/%d\n", name, i, quoted.c_str(), static_cast<unsigned long long>(b), more); };
        const auto fl = [](float x) { return x != x ? 0x7FC00000u : bits(x); };
        const auto db = [](double x) { return x != x ? 0x7FF8000000000000ull : bits(x); };
        char *end = nullptr;
        const float a = std::strtof(s, &end);
        put("strtof", fl(a), static_cast<int>(end - s));
        const double b = std::strtod(s, &end);
        put("strtod", db(b), static_cast<int>(end - s));
        put("atof", db(std::atof(s)), 0);
        float c = -99;
        const int got = std::sscanf(s, "%f", &c);
        put("sscanf_f", fl(c), got);
        std::istringstream in(v[i]);
        float d = -99;
        in >> d;
        put("stream_f", fl(d), in.fail() ? 0 : 1);
        std::istringstream in2(v[i]);
        double e = -99;
        in2 >> e;
        put("stream_d", db(e), in2.fail() ? 0 : 1);
        put("strtol", static_cast<std::uint64_t>(std::strtol(s, &end, 10)), static_cast<int>(end - s));
    }
}
void formatting() {
    const auto &v = inputs();
    for (std::size_t i = 0; i < 2000; ++i) {
        const float x = v[i * 2];
        const double d = static_cast<double>(x);
        char t[512];
        const auto put = [&](const char *name) {
            for (char *c = t; *c; ++c) if (*c == ' ') *c = '_';
            std::fprintf(g_out, "%s %zu %08x \"%s\"\n", name, i, bits(x), t);
        };
        std::snprintf(t, sizeof t, "%f", d), put("printf_f");
        std::snprintf(t, sizeof t, "%g", d), put("printf_g");
        std::snprintf(t, sizeof t, "%.0f", d), put("printf_.0f");
        std::snprintf(t, sizeof t, "%.1f", d), put("printf_.1f");
        std::snprintf(t, sizeof t, "%.2f", d), put("printf_.2f");
        std::snprintf(t, sizeof t, "%.9g", d), put("printf_.9g");
        std::snprintf(t, sizeof t, "%e", d), put("printf_e");
        std::snprintf(t, sizeof t, "%s", std::to_string(x).c_str()), put("to_string");
        std::ostringstream o;
        o << x;
        std::snprintf(t, sizeof t, "%s", o.str().c_str()), put("ostream");
    }
}

template <class V> void order(const char *name, std::size_t n, const V &v) {
    std::fprintf(g_out, "%s %zu -", name, n);
    char sep = ' ';
    for (const auto &e : v) std::fprintf(g_out, "%c%d", sep, static_cast<int>(e)), sep = ',';
    std::fputc('\n', g_out);
}
void sorting() {
    for (const std::size_t n : {5u, 16u, 17u, 31u, 64u, 200u, 1000u}) {  // pairs of (key, place): few keys, so many equal
        struct E { int key, place; explicit operator int() const { return key * 10000 + place; } };
        std::vector<E> v;
        g_seed = static_cast<std::uint32_t>(n);
        for (std::size_t i = 0; i < n; ++i) v.push_back({static_cast<int>(next() >> 16) % 5, static_cast<int>(i)});
        const auto less = [](const E &a, const E &b) { return a.key < b.key; };
        auto a = v;
        std::stable_sort(a.begin(), a.end(), less), order("stable_sort", n, a);
        a = v, std::sort(a.begin(), a.end(), less), order("sort_equal_keys", n, a);
        a = v, std::nth_element(a.begin(), a.begin() + static_cast<std::ptrdiff_t>(n / 2), a.end(), less), order("nth_element", n, a);
        a = v, std::partial_sort(a.begin(), a.begin() + static_cast<std::ptrdiff_t>(n / 2), a.end(), less), order("partial_sort", n, a);
        a = v, std::make_heap(a.begin(), a.end(), less), order("make_heap", n, a);
        a = v, std::partition(a.begin(), a.end(), [](const E &e) { return e.key < 2; }), order("partition", n, a);
    }
}
void hashing() {
    for (const int n : {10, 100, 1000}) {
        std::unordered_map<int, int> m;
        std::unordered_set<std::string> s;
        std::unordered_map<std::string, int> sm;
        g_seed = 99;
        for (int i = 0; i < n; ++i) m[static_cast<int>(next() % 100000u)] = i, s.insert("name" + std::to_string(next() % 100000u)), sm["key" + std::to_string(i)] = i;
        std::vector<int> o, p, q;
        for (const auto &[k, v] : m) o.push_back(k);
        for (const auto &k : s) p.push_back(std::atoi(k.c_str() + 4));
        for (const auto &[k, v] : sm) q.push_back(v);
        order("unordered_map_int_order", static_cast<std::size_t>(n), o), order("unordered_set_string_order", static_cast<std::size_t>(n), p), order("unordered_map_string_order", static_cast<std::size_t>(n), q);
    }
    for (int i = 0; i < 200; ++i) {
        std::fprintf(g_out, "hash_int %d - %zx\n", i, std::hash<int>{}(i * 7919));
        std::fprintf(g_out, "hash_string %d - %zx\n", i, std::hash<std::string>{}("CAR_" + std::to_string(i)));
        std::fprintf(g_out, "hash_float %d - %zx\n", i, std::hash<float>{}(static_cast<float>(i) / 8.0f));
    }
}
void randoms() {
    std::mt19937 mt(1234);
    std::minstd_rand lc(1234);
    std::default_random_engine def(1234);
    for (int i = 0; i < 200; ++i) {
        std::fprintf(g_out, "mt19937 %d - %08x\nminstd_rand %d - %08x\ndefault_random_engine %d - %08x\n", i, static_cast<unsigned>(mt()), i, static_cast<unsigned>(lc()), i, static_cast<unsigned>(def()));
        std::mt19937 e(static_cast<unsigned>(i));
        std::fprintf(g_out, "uniform_int %d - %d\n", i, std::uniform_int_distribution<int>(0, 99)(e));
        std::fprintf(g_out, "uniform_real_f %d - %08x\n", i, bits(std::uniform_real_distribution<float>(-1, 1)(e)));
        std::fprintf(g_out, "normal_f %d - %08x\n", i, bits(std::normal_distribution<float>(0, 1)(e)));
        std::vector<int> v = {0, 1, 2, 3, 4, 5, 6, 7};
        std::shuffle(v.begin(), v.end(), e), order("shuffle", static_cast<std::size_t>(i), v);
    }
    std::srand(1234);
    for (int i = 0; i < 100; ++i) std::fprintf(g_out, "rand %d - %d\n", i, std::rand());
    std::fprintf(g_out, "RAND_MAX 0 - %d\n", RAND_MAX);
}
}  // namespace

// writes <file> (and <file>'s folder's exact_math.txt: native/exact_math.cpp's own table, which must be equal byte for byte)
extern "C" int host_audit(const char *file, const char *data) {
    g_out = std::fopen(file, "w");
    if (!g_out) return 1;
    std::setvbuf(g_out, nullptr, _IOFBF, 1 << 20);
#define F1(n) one(#n, [](auto x) { return std::n(x); })
    F1(sin); F1(cos); F1(tan); F1(asin); F1(acos); F1(atan); F1(exp); F1(exp2); F1(log); F1(log2); F1(log10); F1(sqrt); F1(cbrt); F1(sinh); F1(tanh);
    F1(floor); F1(ceil); F1(trunc); F1(round); F1(nearbyint); F1(rint);
#undef F1
    two("atan2", [](auto x, auto y) { return std::atan2(x, y); }), two("pow", [](auto x, auto y) { return std::pow(x, y); });
    two("hypot", [](auto x, auto y) { return std::hypot(x, y); }), two("fmod", [](auto x, auto y) { return std::fmod(x, y); });
    two("remainder", [](auto x, auto y) { return std::remainder(x, y); });
    const auto &v = inputs();
    for (std::size_t i = 0; i < v.size(); ++i)
        if (std::fabs(v[i]) < 1e9f) std::fprintf(g_out, "lroundf %zu %08x %ld\nlrintf %zu %08x %ld\n", i, bits(v[i]), std::lround(v[i]), i, bits(v[i]), std::lrint(v[i]));
    parsing(data), formatting(), sorting(), hashing(), randoms();
    std::fprintf(g_out, "sizes 0 - long%zu,wchar%zu,longdouble%zu,float_eval%d\n", sizeof(long), sizeof(wchar_t), sizeof(long double), static_cast<int>(FLT_EVAL_METHOD));
    std::fprintf(g_out, "end 0 - end\n");
    const bool ok = std::fflush(g_out) == 0;
    std::fclose(g_out);
    std::string table = file;
    table = table.substr(0, table.find_last_of('/') == std::string::npos ? 0 : table.find_last_of('/') + 1) + "exact_math.txt";
    if (native::exact::write_table) native::exact::write_table(table.c_str());
    return ok ? 0 : 1;
}
