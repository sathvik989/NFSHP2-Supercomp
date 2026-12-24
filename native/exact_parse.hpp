#pragma once

// Decimal numbers read the same on the PC and the console (H154). Boot 10's audit: strtof, sscanf("%f") and istream >> float
// answer differently there (18, 5 and 23 of 2000: the last bit), strtod, atof, strtol and %d the same. So numbers from our
// files that reach the race (tuning, events, the cars' fits, barriers, the track editor's) are read here: strtod, then the
// cast to float, which IEEE fixes. (A rare number can differ in the last bit from what strtof gave: both machines agree on it.)

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <istream>
#include <sstream>
#include <string>
#include <type_traits>

namespace native::exact {

inline float parse_float(const char *text, char **end = nullptr) { return static_cast<float>(std::strtod(text, end)); }

// sscanf for the formats our files use: %d, %f, %<n>s, blanks and plain characters. Returns how many values were read.
inline int scan(const char *text, const char *format, ...) __attribute__((format(scanf, 2, 3)));
inline int scan(const char *text, const char *format, ...) {
    va_list to;
    va_start(to, format);
    int read = 0;
    const auto blank = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
    for (const char *f = format; *f; ++f) {
        if (blank(*f)) {
            while (blank(*text)) ++text;
            continue;
        }
        if (*f != '%') {
            if (*text != *f) break;
            ++text;
            continue;
        }
        ++f;
        int width = 0;
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        while (blank(*text)) ++text;
        if (!*text) break;
        char *end = nullptr;
        if (*f == 'd') {
            const long v = std::strtol(text, &end, 10);
            if (end == text) break;
            *va_arg(to, int *) = static_cast<int>(v), text = end;
        } else if (*f == 'f') {
            const float v = parse_float(text, &end);
            if (end == text) break;
            *va_arg(to, float *) = v, text = end;
        } else if (*f == 's' && width > 0) {
            char *out = va_arg(to, char *);
            int n = 0;
            while (n < width && *text && !blank(*text)) out[n++] = *text++;
            out[n] = 0;
        } else {
            std::fprintf(stderr, "[exact] scan: a format it does not know: %s\n", format);
            break;
        }
        ++read;
    }
    va_end(to);
    return read;
}

// std::istringstream / std::ifstream reading words and numbers, its floats through parse_float
template <class Stream> struct WordsOf : Stream {
    using Stream::Stream;
    template <class T> WordsOf &operator>>(T &value) {
        if constexpr (std::is_same_v<T, float>) {
            std::string word;
            if (static_cast<std::istream &>(*this) >> word) {
                char *end = nullptr;
                const float v = parse_float(word.c_str(), &end);
                if (end == word.c_str() || *end) this->setstate(std::ios::failbit);
                else value = v;
            }
        } else {
            static_cast<std::istream &>(*this) >> value;
        }
        return *this;
    }
};
using Words = WordsOf<std::istringstream>;

}
