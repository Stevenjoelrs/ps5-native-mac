// libc strings (Strings.cpp, StringExtensions.cpp, AllocatingStrings.cpp, Errors.cpp): guest errno,
// 16-bit guest wchar_t, GuestLongDouble returns, ASCII case folding, loud-free invalid base.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "minitest.hpp"
#include "rt/guest_long_double.hpp"

extern "C" {
int* __error_nid_postfix();
std::int64_t strtol_nid_postfix(const char*, char**, int);
unsigned long long strtoull_nid_postfix(const char*, char**, int);
double strtod_nid_postfix(const char*, char**);
float strtof_nid_postfix(const char*, char**);
GuestLongDouble strtold_nid_postfix(const char*, char**);
double atof_nid_postfix(const char*);
std::div_t div_nid_postfix(int, int);
int strcasecmp_nid_postfix(const char*, const char*);
int strncasecmp_nid_postfix(const char*, const char*, std::size_t);
std::size_t wcslen_nid_postfix(const char16_t*);
int wcscmp_nid_postfix(const char16_t*, const char16_t*);
const char16_t* wcsstr_nid_postfix(const char16_t*, const char16_t*);
const char16_t* wcsrchr_nid_postfix(const char16_t*, char16_t);
long long wcstol_nid_postfix(const char16_t*, char16_t**, int);
double wcstod_nid_postfix(const char16_t*, char16_t**);
std::uint64_t _WStoul_nid_postfix(const char16_t*, char16_t**, int);
char16_t* wmemcpy_nid_postfix(char16_t*, const char16_t*, std::size_t);
char* strtok_nid_postfix(char*, const char*);
std::size_t strcspn_nid_postfix(const char*, const char*);
char* strncat_nid_postfix(char*, const char*, std::size_t);
char* basename_nid_postfix(const char*);
char* strerror_nid_postfix(int);
}

TEST(libc_strtol_overflow_sets_guest_errno) {
    *__error_nid_postfix() = 0;
    char* end = nullptr;
    const auto v = strtol_nid_postfix("123456789012345678901234", &end, 10);
    CHECK(v == INT64_MAX && *__error_nid_postfix() == 34 && *end == '\0');
    *__error_nid_postfix() = 0;
    CHECK(strtoull_nid_postfix("0x1f", &end, 16) == 0x1f && *__error_nid_postfix() == 0);
    // PS5 libc stops at the prefix letter for "0x" without a hex digit
    CHECK(strtol_nid_postfix("0xg", &end, 16) == 0 && *end == 'x');
}

TEST(libc_strtod_family) {
    *__error_nid_postfix() = 0;
    char* end = nullptr;
    CHECK(strtod_nid_postfix("1.5e3xyz", &end) == 1500.0 && std::strcmp(end, "xyz") == 0);
    CHECK(strtod_nid_postfix("1e999", &end) > 1e308 && *__error_nid_postfix() == 34);
    CHECK(strtof_nid_postfix("0.25", nullptr) == 0.25f);
    CHECK(atof_nid_postfix("  -2.5") == -2.5);
    const GuestLongDouble ld = strtold_nid_postfix("3.0", &end);
    CHECK(ld.signExponent == 0x4000 && ld.significand == 0xc000000000000000ull && *end == '\0');
    const auto d = div_nid_postfix(-7, 2);
    CHECK(d.quot == -3 && d.rem == -1);
}

TEST(libc_case_insensitive_compare_is_ascii) {
    CHECK(strcasecmp_nid_postfix("HeLLo", "hello") == 0);
    CHECK(strcasecmp_nid_postfix("a", "B") < 0);
    CHECK(strncasecmp_nid_postfix("ABCx", "abcy", 3) == 0);
    CHECK(strcasecmp_nid_postfix("\xc4", "\xe4") != 0);  // Latin-1 letters are not folded in the C locale
}

TEST(libc_wide_strings_are_16_bit) {
    const char16_t text[] = u"Silent Hill";
    CHECK(wcslen_nid_postfix(text) == 11);
    CHECK(wcscmp_nid_postfix(u"abc", u"abd") < 0);
    CHECK(wcsstr_nid_postfix(text, u"Hill") == text + 7);
    CHECK(wcsrchr_nid_postfix(text, u'l') == text + 10);
    char16_t* end = nullptr;
    const char16_t number[] = u"-42rest";
    CHECK(wcstol_nid_postfix(number, &end, 10) == -42 && end == number + 3);
    CHECK(wcstod_nid_postfix(u"2.5", nullptr) == 2.5);
    char16_t copy[4] = {};
    wmemcpy_nid_postfix(copy, u"abc", 3);
    CHECK(copy[0] == u'a' && copy[2] == u'c' && copy[3] == 0);
}

TEST(libc_wstoul_invalid_base_is_einval_not_exception) {
    *__error_nid_postfix() = 0;
    char16_t* end = nullptr;
    const char16_t text[] = u"12";
    CHECK(_WStoul_nid_postfix(text, &end, 1) == 0 && *__error_nid_postfix() == 22 && end == text);
}

TEST(libc_string_extensions) {
    char buffer[] = "a,b;;c";
    std::string parts;
    for (char* tok = strtok_nid_postfix(buffer, ",;"); tok; tok = strtok_nid_postfix(nullptr, ",;")) parts += tok;
    CHECK(parts == "abc");
    CHECK(strcspn_nid_postfix("hello", "l") == 2);
    char cat[8] = "ab";
    strncat_nid_postfix(cat, "cdef", 2);
    CHECK(std::strcmp(cat, "abcd") == 0);
    *__error_nid_postfix() = 0;
    const std::string longPath(2000, 'x');
    CHECK(basename_nid_postfix(longPath.c_str()) == nullptr && *__error_nid_postfix() == 63);
    CHECK(std::strcmp(basename_nid_postfix("/app0/data/file.pak"), "file.pak") == 0);
}

TEST(libc_strerror_uses_freebsd_numbers) {
    CHECK(std::strcmp(strerror_nid_postfix(35), "Resource temporarily unavailable") == 0);
    CHECK(std::strcmp(strerror_nid_postfix(60), "Operation timed out") == 0);
}
