#!/usr/bin/env python3
"""Generates anyps5_msl_prelude.h: a Metal Shading Language stand-in for clang's C++-for-OpenCL
front end, used by anyps5-shaderc to syntax-check SPIRV-Cross output in the Linux sandbox.

Why C++ for OpenCL (-x clcpp -cl-std=clc++1.0): it has real address spaces (__global, __constant,
__local, __private, __generic) and allows member functions overloaded on them, which MSL's
device/constant/threadgroup/thread need (SPIRV-Cross's spvUnsafeArray overloads operator[] on all
of them). Plain C++ cannot express that.

What is modelled: scalar and vector types with swizzles (via __declspec(property)), matrices,
packed vectors, the math/geometric/integer/relational library, as_type, textures and samplers
(methods accept the sampling option types), atomics (buffer and MSL 3.1 texture atomics),
SIMD-group and quad functions, barriers, fragment functions, mesh output objects, metal::array.
What is lenient: texture method argument lists are variadic (an undeclared identifier inside them
is still caught); implicit vector/scalar mixing in library calls is accepted.
What is not modelled: Metal-specific semantic rules (which address spaces a function may take,
resource limits, attribute validity). Those are checked by `xcrun metal` on the Mac.

Run: python3 gen_shim.py > anyps5_msl_prelude.h
"""
import itertools

SCALARS = [
    # (msl name, C type, is_float, is_signed)
    ("bool", "bool", False, False),
    ("char", "signed char", False, True),
    ("uchar", "unsigned char", False, False),
    ("short", "short", False, True),
    ("ushort", "unsigned short", False, False),
    ("int", "int", False, True),
    ("uint", "unsigned int", False, False),
    ("long", "long", False, True),
    ("ulong", "unsigned long", False, False),
    ("half", "half", True, True),
    ("float", "float", True, True),
]

def swizzles(n, letters):
    comps = letters[:n]
    for length in range(1, 5):
        for combo in itertools.product(range(n), repeat=length):
            yield "".join(comps[i] for i in combo), combo

def vec_specialization(n):
    out = []
    out.append(f"template<typename T> struct vec<T, {n}> {{")
    out.append(f"    T c[{n}];")
    out.append("    vec() = default;")
    out.append("    vec(const vec&) = default;")
    out.append("    vec& operator=(const vec&) = default;")
    # A template is never a copy constructor, so vec stays trivially copyable (usable as an entry
    # point parameter) while still copying out of the __constant address space.
    out.append("    template<typename U, typename = enable_if_t<is_same<U, T>::value>> constexpr vec(const __constant vec<U, %d>& o) : c{" % n + ", ".join(f"o.c[{i}]" for i in range(n)) + "} {}")
    out.append("    template<typename U, typename = enable_if_t<is_scalar_v<U>>> constexpr vec(U s) : c{" + ", ".join("T(s)" for _ in range(n)) + "} {}")
    out.append("    template<typename U> constexpr explicit vec(const vec<U, %d>& o) : c{" % n + ", ".join(f"T(o.c[{i}])" for i in range(n)) + "} {}")
    out.append("    template<typename A, typename B, typename... R, typename = enable_if_t<(component_count_v<A> + component_count_v<B> + (0 + ... + component_count_v<R>)) == %d>>" % n)
    out.append("    constexpr vec(const A& a, const B& b, const R&... r) : c{} { int i = 0; detail::put_components(c, i, a, b, r...); }")
    out.append("    T& operator[](int i) { return c[i]; }")
    out.append("    const T& operator[](int i) const { return c[i]; }")
    out.append("    const __constant T& operator[](int i) const __constant { return c[i]; }")
    for letters in ("xyzw", "rgba"):
        for name, combo in swizzles(n, letters):
            length = len(combo)
            rtype = "T" if length == 1 else f"vec<T, {length}>"
            build = f"c[{combo[0]}]" if length == 1 else f"vec<T, {length}>(" + ", ".join(f"c[{i}]" for i in combo) + ")"
            out.append(f"    {rtype} get_{name}() const {{ return {build}; }}")
            out.append(f"    {rtype} get_{name}() const __constant {{ return {build}; }}")
            if len(set(combo)) == length:
                if length == 1:
                    assign = f"c[{combo[0]}] = v;"
                else:
                    assign = " ".join(f"c[{ci}] = v.c[{vi}];" for vi, ci in enumerate(combo))
                out.append(f"    void put_{name}({rtype} v) {{ {assign} }}")
                out.append(f"    __declspec(property(get = get_{name}, put = put_{name})) {rtype} {name};")
            else:
                out.append(f"    __declspec(property(get = get_{name})) {rtype} {name};")
    out.append("};")
    return "\n".join(out)

def main():
    p = []
    p.append(HEADER)
    for n in (2, 3, 4):
        p.append(vec_specialization(n))
    p.append(VEC_OPERATORS)
    for name, ctype, is_float, is_signed in SCALARS:
        for n in (2, 3, 4):
            p.append(f"typedef vec<{name}, {n}> {name}{n};")
            p.append(f"typedef vec<{name}, {n}> packed_{name}{n};")
        if is_float:
            for c in (2, 3, 4):
                for r in (2, 3, 4):
                    p.append(f"typedef matrix<{name}, {c}, {r}> {name}{c}x{r};")
    p.append(LIBRARY)
    p.append(COMPLETE)
    print("\n".join(p))

HEADER = r"""// GENERATED by gen_shim.py -- do not edit. Metal Shading Language stand-in for clang -x clcpp.
#ifndef ANYPS5_MSL_PRELUDE_H
#define ANYPS5_MSL_PRELUDE_H
#pragma OPENCL EXTENSION cl_khr_fp16 : enable

// ---- address spaces and function qualifiers -------------------------------------------------
#define device __global
// MSL has more address spaces than C++ for OpenCL's five. constant is modelled as __global because
// MSL copies constant structs into thread memory, which C++ for OpenCL's implicit copy operators
// cannot do from __constant (writes through constant pointers are therefore not caught here;
// xcrun metal catches them). object_data is __global (entry-point references must be global),
// ray_data is __private, threadgroup_imageblock is __local. Overloads made identical by this are
// removed by the check's pre-pass (SyntaxCheck.hpp).
#define constant __global
#define threadgroup __local
#define thread __private
#define object_data __global
#define ray_data __private
#define threadgroup_imageblock __local
#define kernel __kernel
// OpenCL 2.0 predeclares these atomic type names; MSL declares its own.
#define atomic_int anyps5_atomic_int
#define atomic_uint anyps5_atomic_uint
#define atomic_bool anyps5_atomic_bool
#define atomic_float anyps5_atomic_float
#define atomic_long anyps5_atomic_long
#define atomic_ulong anyps5_atomic_ulong
#define atomic_flag anyps5_atomic_flag
// OpenCL keywords that MSL uses as plain identifiers (access::read_write, ...).
#define read_write anyps5_read_write
#define read_only anyps5_read_only
#define write_only anyps5_write_only
#define vertex
#define fragment
#define METAL_FUNC inline
#define __METAL_VERSION__ 310

typedef unsigned char uchar;
typedef unsigned short ushort;
typedef unsigned int uint;
typedef unsigned long ulong;
typedef __SIZE_TYPE__ size_t;
typedef __PTRDIFF_TYPE__ ptrdiff_t;

// The check's pre-pass rewrites both result operands X of every ?: to (__anyps5_prv{}, X)
// (WrapTernaryOperands in SyntaxCheck.hpp): clang's C++ for OpenCL finds no common type for a
// __private class lvalue and a class prvalue. This comma overload takes and returns X by value, so
// both operands become prvalues of their own type; for a void X the built-in comma applies.
struct __anyps5_prv {};
template<typename T> constexpr T operator,(__anyps5_prv, T v) { return v; }
typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef short int16_t;
typedef unsigned short uint16_t;
typedef int int32_t;
typedef unsigned int uint32_t;
typedef long int64_t;
typedef unsigned long uint64_t;

// Brace-initialisation needs std::initializer_list with this exact shape.
namespace std {
template<typename E> class initializer_list {
    const E* first_;
    size_t size_;
    constexpr initializer_list(const E* b, size_t n) : first_(b), size_(n) {}
public:
    constexpr initializer_list() : first_(nullptr), size_(0) {}
    constexpr size_t size() const { return size_; }
    constexpr const E* begin() const { return first_; }
    constexpr const E* end() const { return first_ + size_; }
};
}

namespace metal {
using std::initializer_list;

// ---- minimal type traits (no libc++ in this mode) -------------------------------------------
template<bool B, typename T = void> struct enable_if {};
template<typename T> struct enable_if<true, T> { typedef T type; };
template<bool B, typename T = void> using enable_if_t = typename enable_if<B, T>::type;
template<typename T> struct remove_as { typedef T type; };
template<typename T> struct remove_as<__private T> { typedef T type; };
template<typename T> struct remove_as<__global T> { typedef T type; };
template<typename T> struct remove_as<__constant T> { typedef T type; };
template<typename T> struct remove_as<__local T> { typedef T type; };
template<typename T> struct remove_as<__generic T> { typedef T type; };
template<typename T> struct remove_cv { typedef typename remove_as<T>::type type; };
template<typename T> struct remove_cv<const T> { typedef typename remove_as<T>::type type; };
template<typename T> struct remove_cv<volatile T> { typedef typename remove_as<T>::type type; };
template<typename T> struct remove_cv<const volatile T> { typedef typename remove_as<T>::type type; };
// __is_arithmetic also covers the double of unsuffixed literals (0.5), which MSL treats as float
// and which cannot be named here without cl_khr_fp64.
template<typename T> struct is_scalar_impl { static constexpr bool value = __is_arithmetic(T); };
template<typename T> constexpr bool is_scalar_v = is_scalar_impl<typename remove_cv<T>::type>::value;
template<typename T> constexpr bool is_scalar = is_scalar_v<T>;

template<typename T, int N> struct vec;
template<typename T> struct component_count { static constexpr int value = 1; };
template<typename T, int N> struct component_count<vec<T, N>> { static constexpr int value = N; };
template<typename T> constexpr int component_count_v = component_count<typename remove_cv<T>::type>::value;
template<typename T> struct scalar_of { typedef T type; };
template<typename T, int N> struct scalar_of<vec<T, N>> { typedef T type; };
template<typename T> T&& declval();
template<typename T> struct is_integral { static constexpr bool value = false; };
#define ANYPS5_INTEGRAL(T) template<> struct is_integral<T> { static constexpr bool value = true; };
ANYPS5_INTEGRAL(bool) ANYPS5_INTEGRAL(char) ANYPS5_INTEGRAL(signed char) ANYPS5_INTEGRAL(unsigned char) ANYPS5_INTEGRAL(short)
ANYPS5_INTEGRAL(unsigned short) ANYPS5_INTEGRAL(int) ANYPS5_INTEGRAL(unsigned int) ANYPS5_INTEGRAL(long) ANYPS5_INTEGRAL(unsigned long)
#undef ANYPS5_INTEGRAL
// Metal's type traits also hold for vectors of the scalar type (is_integral_v<int4> is true).
template<typename T, int N> struct is_integral<vec<T, N>> { static constexpr bool value = is_integral<T>::value; };
template<typename T> struct is_integral<const T> { static constexpr bool value = is_integral<T>::value; };
template<typename T> constexpr bool is_integral_v = is_integral<T>::value;
template<typename T> struct is_signed { static constexpr bool value = T(-1) < T(0); };
template<typename T> struct make_unsigned { typedef T type; };
template<> struct make_unsigned<int> { typedef uint type; };
template<> struct make_unsigned<short> { typedef ushort type; };
template<> struct make_unsigned<char> { typedef uchar type; };
template<> struct make_unsigned<long> { typedef ulong type; };
template<typename T> struct make_signed { typedef T type; };
template<> struct make_signed<uint> { typedef int type; };
template<> struct make_signed<ushort> { typedef short type; };
template<> struct make_signed<uchar> { typedef char type; };
template<> struct make_signed<ulong> { typedef long type; };
template<bool B, typename T, typename F> struct conditional { typedef T type; };
template<typename T, typename F> struct conditional<false, T, F> { typedef F type; };
template<typename T> struct remove_reference { typedef T type; };
template<typename T> struct remove_reference<T&> { typedef T type; };
template<typename T, typename U> struct is_same { static constexpr bool value = false; };
template<typename T> struct is_same<T, T> { static constexpr bool value = true; };

namespace detail {
template<typename T, typename U> constexpr void put_components(T* c, int& i, const U& u) {
    if constexpr (component_count_v<U> == 1) { c[i++] = T(u); }
    else { for (int k = 0; k < component_count_v<U>; ++k) c[i++] = T(u.c[k]); }
}
template<typename T, typename U, typename... R> constexpr void put_components(T* c, int& i, const U& u, const R&... r) {
    put_components(c, i, u);
    put_components(c, i, r...);
}
}
"""

VEC_OPERATORS = r"""
// ---- vector operators ----------------------------------------------------------------------
template<typename A, typename B> struct binary_result;
template<typename T, int N> struct binary_result<vec<T, N>, vec<T, N>> { typedef vec<T, N> type; typedef T scalar; static constexpr int n = N; };
template<typename T, int N, typename S> struct binary_result<vec<T, N>, S> { typedef vec<T, N> type; typedef T scalar; static constexpr int n = N; };
template<typename T, int N, typename S> struct binary_result<S, vec<T, N>> { typedef vec<T, N> type; typedef T scalar; static constexpr int n = N; };
template<typename T, int N> constexpr T anyps5_component(vec<T, N> v, int i) { return v.c[i]; }
template<typename S> constexpr S anyps5_component(S s, int) { return s; }

#define ANYPS5_VEC_BINARY(OP) \
template<typename T, int N> vec<T, N> operator OP(vec<T, N> a, vec<T, N> b) { vec<T, N> r; for (int i = 0; i < N; ++i) r.c[i] = T(a.c[i] OP b.c[i]); return r; } \
template<typename T, int N, typename S, typename = enable_if_t<is_scalar_v<S>>> vec<T, N> operator OP(vec<T, N> a, S b) { vec<T, N> r; for (int i = 0; i < N; ++i) r.c[i] = T(a.c[i] OP T(b)); return r; } \
template<typename T, int N, typename S, typename = enable_if_t<is_scalar_v<S>>> vec<T, N> operator OP(S a, vec<T, N> b) { vec<T, N> r; for (int i = 0; i < N; ++i) r.c[i] = T(T(a) OP b.c[i]); return r; } \
template<typename T, int N, typename U> vec<T, N>& operator OP##=(vec<T, N>& a, U b) { a = a OP b; return a; }
ANYPS5_VEC_BINARY(+) ANYPS5_VEC_BINARY(-) ANYPS5_VEC_BINARY(*) ANYPS5_VEC_BINARY(/) ANYPS5_VEC_BINARY(%)
ANYPS5_VEC_BINARY(&) ANYPS5_VEC_BINARY(|) ANYPS5_VEC_BINARY(^) ANYPS5_VEC_BINARY(<<) ANYPS5_VEC_BINARY(>>)
#undef ANYPS5_VEC_BINARY

#define ANYPS5_VEC_COMPARE(OP) \
template<typename T, int N> vec<bool, N> operator OP(vec<T, N> a, vec<T, N> b) { vec<bool, N> r; for (int i = 0; i < N; ++i) r.c[i] = a.c[i] OP b.c[i]; return r; } \
template<typename T, int N, typename S, typename = enable_if_t<is_scalar_v<S>>> vec<bool, N> operator OP(vec<T, N> a, S b) { vec<bool, N> r; for (int i = 0; i < N; ++i) r.c[i] = a.c[i] OP T(b); return r; } \
template<typename T, int N, typename S, typename = enable_if_t<is_scalar_v<S>>> vec<bool, N> operator OP(S a, vec<T, N> b) { vec<bool, N> r; for (int i = 0; i < N; ++i) r.c[i] = T(a) OP b.c[i]; return r; }
ANYPS5_VEC_COMPARE(==) ANYPS5_VEC_COMPARE(!=) ANYPS5_VEC_COMPARE(<) ANYPS5_VEC_COMPARE(<=) ANYPS5_VEC_COMPARE(>) ANYPS5_VEC_COMPARE(>=)
ANYPS5_VEC_COMPARE(&&) ANYPS5_VEC_COMPARE(||)
#undef ANYPS5_VEC_COMPARE
template<typename T, int N> vec<T, N> operator-(vec<T, N> a) { vec<T, N> r; for (int i = 0; i < N; ++i) r.c[i] = T(-a.c[i]); return r; }
template<typename T, int N> vec<T, N> operator+(vec<T, N> a) { return a; }
template<typename T, int N> vec<T, N> operator~(vec<T, N> a) { vec<T, N> r; for (int i = 0; i < N; ++i) r.c[i] = T(~a.c[i]); return r; }
template<typename T, int N> vec<bool, N> operator!(vec<T, N> a) { vec<bool, N> r; for (int i = 0; i < N; ++i) r.c[i] = !a.c[i]; return r; }
template<typename T, int N> vec<T, N>& operator++(vec<T, N>& a) { for (int i = 0; i < N; ++i) ++a.c[i]; return a; }
template<typename T, int N> vec<T, N>& operator--(vec<T, N>& a) { for (int i = 0; i < N; ++i) --a.c[i]; return a; }

// ---- matrices --------------------------------------------------------------------------------
template<typename T, int C, int R> struct matrix {
    vec<T, R> columns[C];
    matrix() = default;
    matrix(const matrix&) = default;
    matrix& operator=(const matrix&) = default;
    template<typename U, typename = enable_if_t<is_same<U, T>::value>> constexpr matrix(const __constant matrix<U, C, R>& o) : columns{} { for (int i = 0; i < C; ++i) columns[i] = vec<T, R>(o.columns[i]); }
    template<typename S, typename = enable_if_t<is_scalar_v<S>>> constexpr explicit matrix(S diagonal) : columns{} { for (int i = 0; i < C && i < R; ++i) columns[i].c[i] = T(diagonal); }
    template<typename... V, typename = enable_if_t<sizeof...(V) == C && C != 1>> constexpr matrix(const V&... v) : columns{vec<T, R>(v)...} {}
    template<typename U> constexpr explicit matrix(const matrix<U, C, R>& o) : columns{} { for (int i = 0; i < C; ++i) columns[i] = vec<T, R>(o.columns[i]); }
    vec<T, R>& operator[](int i) { return columns[i]; }
    const vec<T, R>& operator[](int i) const { return columns[i]; }
    const __constant vec<T, R>& operator[](int i) const __constant { return columns[i]; }
};
template<typename T, int C, int R> vec<T, R> operator*(matrix<T, C, R> m, vec<T, C> v) { vec<T, R> r(T(0)); for (int i = 0; i < C; ++i) r = r + m.columns[i] * v.c[i]; return r; }
template<typename T, int C, int R> vec<T, C> operator*(vec<T, R> v, matrix<T, C, R> m) { vec<T, C> r; for (int i = 0; i < C; ++i) { T s = T(0); for (int k = 0; k < R; ++k) s += v.c[k] * m.columns[i].c[k]; r.c[i] = s; } return r; }
template<typename T, int K, int C, int R> matrix<T, C, R> operator*(matrix<T, K, R> a, matrix<T, C, K> b) { matrix<T, C, R> r; for (int i = 0; i < C; ++i) r.columns[i] = a * b.columns[i]; return r; }
template<typename T, int C, int R, typename S, typename = enable_if_t<is_scalar_v<S>>> matrix<T, C, R> operator*(matrix<T, C, R> a, S s) { matrix<T, C, R> r; for (int i = 0; i < C; ++i) r.columns[i] = a.columns[i] * s; return r; }
template<typename T, int C, int R, typename S, typename = enable_if_t<is_scalar_v<S>>> matrix<T, C, R> operator*(S s, matrix<T, C, R> a) { return a * s; }
template<typename T, int C, int R> matrix<T, C, R> operator+(matrix<T, C, R> a, matrix<T, C, R> b) { matrix<T, C, R> r; for (int i = 0; i < C; ++i) r.columns[i] = a.columns[i] + b.columns[i]; return r; }
template<typename T, int C, int R> matrix<T, C, R> operator-(matrix<T, C, R> a, matrix<T, C, R> b) { matrix<T, C, R> r; for (int i = 0; i < C; ++i) r.columns[i] = a.columns[i] - b.columns[i]; return r; }
template<typename T, int C, int R> matrix<T, C, R> operator-(matrix<T, C, R> a) { matrix<T, C, R> r; for (int i = 0; i < C; ++i) r.columns[i] = -a.columns[i]; return r; }
template<typename T, int C, int R, typename U> matrix<T, C, R>& operator*=(matrix<T, C, R>& a, U b) { a = a * b; return a; }
template<typename T, int C, int R> matrix<T, R, C> transpose(matrix<T, C, R> m) { matrix<T, R, C> r; for (int i = 0; i < C; ++i) for (int k = 0; k < R; ++k) r.columns[k].c[i] = m.columns[i].c[k]; return r; }
template<typename T, int N> T determinant(const matrix<T, N, N>&) { return T(0); }
"""

LIBRARY = r"""
// ---- metal::array ----------------------------------------------------------------------------
template<typename T, size_t N> struct array {
    T elements[N ? N : 1];
    thread T& operator[](size_t i) thread { return elements[i]; }
    const thread T& operator[](size_t i) const thread { return elements[i]; }
    device T& operator[](size_t i) device { return elements[i]; }
    const device T& operator[](size_t i) const device { return elements[i]; }
    threadgroup T& operator[](size_t i) threadgroup { return elements[i]; }
    const threadgroup T& operator[](size_t i) const threadgroup { return elements[i]; }
    constexpr size_t size() const { return N; }
    constexpr size_t size() const constant { return N; }
};
template<typename T, size_t N> using array_ref = array<T, N>;

// ---- reinterpretation ------------------------------------------------------------------------
template<typename To, typename From> To as_type(From from) { return __builtin_bit_cast(To, from); }

// ---- elementwise library ---------------------------------------------------------------------
#define ANYPS5_UNARY(NAME, EXPR) \
template<typename T, typename = enable_if_t<is_scalar_v<T>>> T NAME(T x) { return T(EXPR); } \
template<typename T, int N> vec<T, N> NAME(vec<T, N> v) { vec<T, N> r; for (int i = 0; i < N; ++i) r.c[i] = NAME(v.c[i]); return r; }
#define ANYPS5_BINARY(NAME, EXPR) \
template<typename T, typename U, typename = enable_if_t<is_scalar_v<T> && is_scalar_v<U>>> T NAME(T x, U y0) { T y = T(y0); return T(EXPR); } \
template<typename T, int N> vec<T, N> NAME(vec<T, N> a, vec<T, N> b) { vec<T, N> r; for (int i = 0; i < N; ++i) r.c[i] = NAME(a.c[i], b.c[i]); return r; } \
template<typename T, int N, typename S, typename = enable_if_t<is_scalar_v<S>>> vec<T, N> NAME(vec<T, N> a, S b) { return NAME(a, vec<T, N>(b)); }
#define ANYPS5_TERNARY(NAME, EXPR) \
template<typename T, typename U, typename V, typename = enable_if_t<is_scalar_v<T>>> T NAME(T x, U y0, V z0) { T y = T(y0); T z = T(z0); return T(EXPR); } \
template<typename T, int N, typename U, typename V> vec<T, N> NAME(vec<T, N> a, U b, V c) { vec<T, N> r; for (int i = 0; i < N; ++i) r.c[i] = NAME(a.c[i], anyps5_component(b, i), anyps5_component(c, i)); return r; }

ANYPS5_UNARY(abs, x < T(0) ? -x : x)
ANYPS5_UNARY(sqrt, x) ANYPS5_UNARY(rsqrt, x) ANYPS5_UNARY(exp, x) ANYPS5_UNARY(exp2, x) ANYPS5_UNARY(exp10, x)
ANYPS5_UNARY(log, x) ANYPS5_UNARY(log2, x) ANYPS5_UNARY(log10, x)
ANYPS5_UNARY(sin, x) ANYPS5_UNARY(cos, x) ANYPS5_UNARY(tan, x) ANYPS5_UNARY(asin, x) ANYPS5_UNARY(acos, x) ANYPS5_UNARY(atan, x)
ANYPS5_UNARY(sinh, x) ANYPS5_UNARY(cosh, x) ANYPS5_UNARY(tanh, x) ANYPS5_UNARY(asinh, x) ANYPS5_UNARY(acosh, x) ANYPS5_UNARY(atanh, x)
ANYPS5_UNARY(sinpi, x) ANYPS5_UNARY(cospi, x) ANYPS5_UNARY(tanpi, x)
ANYPS5_UNARY(floor, x) ANYPS5_UNARY(ceil, x) ANYPS5_UNARY(round, x) ANYPS5_UNARY(rint, x) ANYPS5_UNARY(trunc, x) ANYPS5_UNARY(fract, x)
// Metal's sign() exists for floating-point types only; SPIRV-Cross adds its own integer sign()
// template, which must not become ambiguous with this one.
template<typename T, typename = enable_if_t<is_scalar_v<T> && !is_integral_v<T>>> T sign(T x) { return x; }
template<typename T, int N, typename = enable_if_t<!is_integral_v<T>>> vec<T, N> sign(vec<T, N> v) { return v; }
ANYPS5_UNARY(saturate, x) ANYPS5_UNARY(fabs, x)
ANYPS5_UNARY(popcount, x) ANYPS5_UNARY(clz, x) ANYPS5_UNARY(ctz, x) ANYPS5_UNARY(reverse_bits, x)
ANYPS5_UNARY(dfdx, x) ANYPS5_UNARY(dfdy, x) ANYPS5_UNARY(fwidth, x)
ANYPS5_UNARY(quad_broadcast_first_unused, x)
ANYPS5_BINARY(min, x < y ? x : y) ANYPS5_BINARY(max, x < y ? y : x) ANYPS5_BINARY(fmin, x < y ? x : y) ANYPS5_BINARY(fmax, x < y ? y : x)
ANYPS5_BINARY(pow, x) ANYPS5_BINARY(powr, x) ANYPS5_BINARY(atan2, x) ANYPS5_BINARY(fmod, x) ANYPS5_BINARY(fdim, x) ANYPS5_BINARY(step, x)
ANYPS5_BINARY(mulhi, x) ANYPS5_BINARY(absdiff, x) ANYPS5_BINARY(addsat, x) ANYPS5_BINARY(subsat, x) ANYPS5_BINARY(hadd, x) ANYPS5_BINARY(rhadd, x)
ANYPS5_BINARY(rotate, x) ANYPS5_BINARY(copysign, x) ANYPS5_BINARY(nextafter, x)
ANYPS5_TERNARY(clamp, x < y ? y : (z < x ? z : x)) ANYPS5_TERNARY(mix, x) ANYPS5_TERNARY(fma, x * y + z) ANYPS5_TERNARY(smoothstep, x) ANYPS5_TERNARY(mad, x * y + z)
ANYPS5_TERNARY(madhi, x) ANYPS5_TERNARY(madsat, x) ANYPS5_TERNARY(median3, x) ANYPS5_TERNARY(min3, x) ANYPS5_TERNARY(max3, x)

template<typename T, typename = enable_if_t<is_scalar_v<T>>> bool isnan(T) { return false; }
template<typename T, int N> vec<bool, N> isnan(const vec<T, N>&) { return vec<bool, N>(false); }
template<typename T, typename = enable_if_t<is_scalar_v<T>>> bool isinf(T) { return false; }
template<typename T, int N> vec<bool, N> isinf(const vec<T, N>&) { return vec<bool, N>(false); }
template<typename T, typename = enable_if_t<is_scalar_v<T>>> bool isfinite(T) { return true; }
template<typename T, int N> vec<bool, N> isfinite(const vec<T, N>&) { return vec<bool, N>(true); }
template<typename T, typename U, typename = enable_if_t<is_scalar_v<T>>> bool isunordered(T, U) { return false; }
template<typename T, int N> vec<bool, N> isunordered(vec<T, N>, vec<T, N>) { return vec<bool, N>(false); }
template<typename T, typename U, typename = enable_if_t<is_scalar_v<T>>> bool isordered(T, U) { return true; }
template<typename T, int N> vec<bool, N> isordered(vec<T, N>, vec<T, N>) { return vec<bool, N>(true); }
template<typename T, typename = enable_if_t<is_scalar_v<T>>> bool isnormal(T) { return true; }
template<typename T, int N> vec<bool, N> isnormal(vec<T, N>) { return vec<bool, N>(true); }
template<typename T, typename = enable_if_t<is_scalar_v<T>>> bool signbit(T x) { return x < T(0); }
template<typename T, int N> vec<bool, N> signbit(vec<T, N> v) { return v < T(0); }
template<typename T, int N> bool all(vec<T, N> v) { for (int i = 0; i < N; ++i) if (!v.c[i]) return false; return true; }
template<typename T, int N> bool any(vec<T, N> v) { for (int i = 0; i < N; ++i) if (v.c[i]) return true; return false; }
inline bool all(bool b) { return b; }
inline bool any(bool b) { return b; }
template<typename T, typename C> T select(T a, T b, C c) { (void)c; return a; }
template<typename T, int N> T dot(vec<T, N> a, vec<T, N> b) { T s = T(0); for (int i = 0; i < N; ++i) s += a.c[i] * b.c[i]; return s; }
template<typename T> vec<T, 3> cross(vec<T, 3> a, vec<T, 3> b) { return vec<T, 3>(a.c[1] * b.c[2] - a.c[2] * b.c[1], a.c[2] * b.c[0] - a.c[0] * b.c[2], a.c[0] * b.c[1] - a.c[1] * b.c[0]); }
template<typename T, int N> T length(vec<T, N> a) { return dot(a, a); }
template<typename T, int N> T length_squared(vec<T, N> a) { return dot(a, a); }
template<typename T, typename = enable_if_t<is_scalar_v<T>>> T length(T a) { return a; }
template<typename T, int N> T distance(vec<T, N> a, vec<T, N> b) { return length(a - b); }
template<typename T, typename = enable_if_t<is_scalar_v<T>>> T distance(T a, T b) { return a - b; }
template<typename T, int N> T distance_squared(vec<T, N> a, vec<T, N> b) { return length(a - b); }
template<typename T, int N> vec<T, N> normalize(vec<T, N> a) { return a; }
template<typename T> T reflect(T i, T n) { return i - n; }
template<typename T, typename S> T refract(T i, T n, S) { return i - n; }
template<typename T> T faceforward(T n, const T&, const T&) { return n; }
template<typename T, typename E> T ldexp(T x, const E&) { return x; }
template<typename T, typename E> T frexp(T x, thread E&) { return x; }
template<typename T, typename E> T modf(T x, thread E&) { return x; }
template<typename T, typename U, typename V> T extract_bits(T x, U, V) { return x; }
template<typename T, typename U, typename V> T insert_bits(T x, const T&, U, V) { return x; }
template<typename T> T divide(T a, T b) { return a / b; }

#define ANYPS5_NS(NS) namespace NS { using metal::abs; using metal::sqrt; using metal::rsqrt; using metal::exp; using metal::exp2; using metal::log; \
    using metal::log2; using metal::sin; using metal::cos; using metal::tan; using metal::asin; using metal::acos; using metal::atan; using metal::atan2; \
    using metal::pow; using metal::powr; using metal::min; using metal::max; using metal::fmin; using metal::fmax; using metal::clamp; using metal::mix; \
    using metal::normalize; using metal::length; using metal::distance; using metal::fma; using metal::floor; using metal::ceil; using metal::round; \
    using metal::trunc; using metal::fract; using metal::sign; using metal::step; using metal::smoothstep; using metal::saturate; using metal::fmod; \
    using metal::sinh; using metal::cosh; using metal::tanh; using metal::divide; using metal::rint; using metal::exp10; using metal::log10; using metal::fabs; \
    using metal::isnan; using metal::isinf; using metal::dot; using metal::cross; }
ANYPS5_NS(fast) ANYPS5_NS(precise)
#undef ANYPS5_NS

// ---- packing ---------------------------------------------------------------------------------
inline float4 unpack_unorm4x8_to_float(uint) { return float4(0.0f); }
inline float4 unpack_snorm4x8_to_float(uint) { return float4(0.0f); }
inline half4 unpack_unorm4x8_to_half(uint) { return half4(0.0f); }
inline half4 unpack_snorm4x8_to_half(uint) { return half4(0.0f); }
inline float2 unpack_unorm2x16_to_float(uint) { return float2(0.0f); }
inline float2 unpack_snorm2x16_to_float(uint) { return float2(0.0f); }
inline half2 unpack_unorm2x16_to_half(uint) { return half2(0.0f); }
inline half2 unpack_snorm2x16_to_half(uint) { return half2(0.0f); }
inline float4 unpack_unorm4x8_srgb_to_float(uint) { return float4(0.0f); }
inline float3 unpack_unorm10a2_to_float(uint) { return float3(0.0f); }
template<typename V> uint pack_float_to_unorm4x8(const V&) { return 0u; }
template<typename V> uint pack_float_to_snorm4x8(const V&) { return 0u; }
template<typename V> uint pack_float_to_unorm2x16(const V&) { return 0u; }
template<typename V> uint pack_float_to_snorm2x16(const V&) { return 0u; }
template<typename V> uint pack_half_to_unorm4x8(const V&) { return 0u; }
template<typename V> uint pack_half_to_snorm4x8(const V&) { return 0u; }
template<typename V> uint pack_half_to_unorm2x16(const V&) { return 0u; }
template<typename V> uint pack_half_to_snorm2x16(const V&) { return 0u; }
template<typename V> uint pack_float_to_srgb_unorm4x8(const V&) { return 0u; }

// ---- textures and samplers -------------------------------------------------------------------
enum class access { sample, read, write, read_write };
enum class filter { nearest, linear, bicubic };
enum class mip_filter { none, nearest, linear };
enum class address { repeat, mirrored_repeat, clamp_to_edge, clamp_to_zero, clamp_to_border, mirrored_clamp_to_edge };
enum class coord { normalized, pixel };
enum class border_color { transparent_black, opaque_black, opaque_white };
enum class compare_func { never, less, less_equal, greater, greater_equal, equal, not_equal, always };
enum class max_anisotropy { };
enum class lod_clamp { };
enum class component { x, y, z, w };
enum class reduction { weighted_average, minimum, maximum };
namespace detail_sampler {
struct s_arg { template<typename E> constexpr s_arg(E) {} };
}
struct sampler {
    sampler() = default;
    template<typename U, typename = enable_if_t<is_same<U, sampler>::value>> constexpr sampler(const __constant U&) {}
    template<typename A0, typename... A, typename = enable_if_t<!is_same<typename remove_cv<A0>::type, sampler>::value>> constexpr sampler(A0, A...) {}
};
struct level { float v; constexpr level(float l) : v(l) {} };
struct bias { float v; constexpr bias(float b) : v(b) {} };
struct min_lod_clamp { float v; constexpr min_lod_clamp(float b) : v(b) {} };
struct gradient2d { gradient2d(float2, float2) {} };
struct gradient3d { gradient3d(float3, float3) {} };
struct gradientcube { gradientcube(float3, float3) {} };

struct texture_base {
    template<typename... A> uint get_width(A...) const { return 0u; }
    template<typename... A> uint get_height(A...) const { return 0u; }
    template<typename... A> uint get_depth(A...) const { return 0u; }
    uint get_num_mip_levels() const { return 0u; }
    uint get_array_size() const { return 0u; }
    uint get_num_samples() const { return 0u; }
    template<typename... A> uint get_width(A...) const constant { return 0u; }
    template<typename... A> uint get_height(A...) const constant { return 0u; }
    template<typename... A> uint get_depth(A...) const constant { return 0u; }
    uint get_num_mip_levels() const constant { return 0u; }
    uint get_array_size() const constant { return 0u; }
    uint get_num_samples() const constant { return 0u; }
    void fence() const {}
    void fence() const constant {}
    template<typename... X> float calculate_clamped_lod(sampler, X...) const { return 0.0f; }
    template<typename... X> float calculate_unclamped_lod(sampler, X...) const { return 0.0f; }
    template<typename... X> float calculate_clamped_lod(sampler, X...) const constant { return 0.0f; }
    template<typename... X> float calculate_unclamped_lod(sampler, X...) const constant { return 0.0f; }
};
template<typename T, access A = access::sample> struct texture_of : texture_base {
    typedef vec<T, 4> value4;
    template<typename... X> value4 sample(sampler, X...) const { return value4(T(0)); }
    template<typename... X> value4 sample(sampler, X...) const constant { return value4(T(0)); }
    template<typename... X> value4 gather(sampler, X...) const { return value4(T(0)); }
    template<typename... X> value4 gather(sampler, X...) const constant { return value4(T(0)); }
    template<typename... X> value4 read(X...) const { return value4(T(0)); }
    template<typename... X> value4 read(X...) const constant { return value4(T(0)); }
    template<typename V, typename... X> void write(V, X...) const {}
    template<typename V, typename... X> void write(V, X...) const constant {}
    template<typename... X> value4 atomic_fetch_add(X...) const { return value4(T(0)); }
    template<typename... X> value4 atomic_fetch_sub(X...) const { return value4(T(0)); }
    template<typename... X> value4 atomic_fetch_and(X...) const { return value4(T(0)); }
    template<typename... X> value4 atomic_fetch_or(X...) const { return value4(T(0)); }
    template<typename... X> value4 atomic_fetch_xor(X...) const { return value4(T(0)); }
    template<typename... X> value4 atomic_fetch_min(X...) const { return value4(T(0)); }
    template<typename... X> value4 atomic_fetch_max(X...) const { return value4(T(0)); }
    template<typename... X> value4 atomic_exchange(X...) const { return value4(T(0)); }
    template<typename... X> value4 atomic_load(X...) const { return value4(T(0)); }
    template<typename... X> void atomic_store(X...) const {}
    template<typename... X> void atomic_max(X...) const {}
    template<typename... X> void atomic_min(X...) const {}
    template<typename C, typename E, typename V> bool atomic_compare_exchange_weak(C, thread E*, V) const { return true; }
    template<typename... X> value4 atomic_fetch_add(X...) const constant { return value4(T(0)); }
    template<typename... X> value4 atomic_fetch_max(X...) const constant { return value4(T(0)); }
    template<typename... X> value4 atomic_fetch_min(X...) const constant { return value4(T(0)); }
    template<typename... X> value4 atomic_exchange(X...) const constant { return value4(T(0)); }
    template<typename C, typename E, typename V> bool atomic_compare_exchange_weak(C, thread E*, V) const constant { return true; }
};
template<typename T, access A = access::sample> struct texture1d : texture_of<T, A> { texture1d() = default; template<typename U, typename = enable_if_t<is_same<U, texture1d>::value>> texture1d(const __constant U&) {} };
template<typename T, access A = access::sample> struct texture1d_array : texture_of<T, A> { texture1d_array() = default; template<typename U, typename = enable_if_t<is_same<U, texture1d_array>::value>> texture1d_array(const __constant U&) {} };
template<typename T, access A = access::sample> struct texture2d : texture_of<T, A> { texture2d() = default; template<typename U, typename = enable_if_t<is_same<U, texture2d>::value>> texture2d(const __constant U&) {} };
template<typename T, access A = access::sample> struct texture2d_array : texture_of<T, A> { texture2d_array() = default; template<typename U, typename = enable_if_t<is_same<U, texture2d_array>::value>> texture2d_array(const __constant U&) {} };
template<typename T, access A = access::read> struct texture2d_ms : texture_of<T, A> { texture2d_ms() = default; template<typename U, typename = enable_if_t<is_same<U, texture2d_ms>::value>> texture2d_ms(const __constant U&) {} };
template<typename T, access A = access::read> struct texture2d_ms_array : texture_of<T, A> { texture2d_ms_array() = default; template<typename U, typename = enable_if_t<is_same<U, texture2d_ms_array>::value>> texture2d_ms_array(const __constant U&) {} };
template<typename T, access A = access::sample> struct texture3d : texture_of<T, A> { texture3d() = default; template<typename U, typename = enable_if_t<is_same<U, texture3d>::value>> texture3d(const __constant U&) {} };
template<typename T, access A = access::sample> struct texturecube : texture_of<T, A> { texturecube() = default; template<typename U, typename = enable_if_t<is_same<U, texturecube>::value>> texturecube(const __constant U&) {} };
template<typename T, access A = access::sample> struct texturecube_array : texture_of<T, A> { texturecube_array() = default; template<typename U, typename = enable_if_t<is_same<U, texturecube_array>::value>> texturecube_array(const __constant U&) {} };
template<typename T, access A = access::read> struct texture_buffer : texture_of<T, A> { texture_buffer() = default; template<typename U, typename = enable_if_t<is_same<U, texture_buffer>::value>> texture_buffer(const __constant U&) {} };
template<typename T, access A = access::sample> struct depth_of : texture_base {
    template<typename... X> T sample(sampler, X...) const { return T(0); }
    template<typename... X> T sample(sampler, X...) const constant { return T(0); }
    template<typename... X> T sample_compare(sampler, X...) const { return T(0); }
    template<typename... X> T sample_compare(sampler, X...) const constant { return T(0); }
    template<typename... X> vec<T, 4> gather(sampler, X...) const { return vec<T, 4>(T(0)); }
    template<typename... X> vec<T, 4> gather(sampler, X...) const constant { return vec<T, 4>(T(0)); }
    template<typename... X> vec<T, 4> gather_compare(sampler, X...) const { return vec<T, 4>(T(0)); }
    template<typename... X> vec<T, 4> gather_compare(sampler, X...) const constant { return vec<T, 4>(T(0)); }
    template<typename... X> T read(X...) const { return T(0); }
    template<typename... X> T read(X...) const constant { return T(0); }
    template<typename V, typename... X> void write(V, X...) const {}
};
template<typename T, access A = access::sample> struct depth2d : depth_of<T, A> { depth2d() = default; template<typename U, typename = enable_if_t<is_same<U, depth2d>::value>> depth2d(const __constant U&) {} };
template<typename T, access A = access::sample> struct depth2d_array : depth_of<T, A> { depth2d_array() = default; template<typename U, typename = enable_if_t<is_same<U, depth2d_array>::value>> depth2d_array(const __constant U&) {} };
template<typename T, access A = access::read> struct depth2d_ms : depth_of<T, A> { depth2d_ms() = default; template<typename U, typename = enable_if_t<is_same<U, depth2d_ms>::value>> depth2d_ms(const __constant U&) {} };
template<typename T, access A = access::read> struct depth2d_ms_array : depth_of<T, A> { depth2d_ms_array() = default; template<typename U, typename = enable_if_t<is_same<U, depth2d_ms_array>::value>> depth2d_ms_array(const __constant U&) {} };
template<typename T, access A = access::sample> struct depthcube : depth_of<T, A> { depthcube() = default; template<typename U, typename = enable_if_t<is_same<U, depthcube>::value>> depthcube(const __constant U&) {} };
template<typename T, access A = access::sample> struct depthcube_array : depth_of<T, A> { depthcube_array() = default; template<typename U, typename = enable_if_t<is_same<U, depthcube_array>::value>> depthcube_array(const __constant U&) {} };

// ---- atomics and barriers --------------------------------------------------------------------
enum memory_order { memory_order_relaxed, memory_order_acquire, memory_order_release, memory_order_acq_rel, memory_order_seq_cst };
enum class mem_flags { mem_none = 0, mem_device = 1, mem_threadgroup = 2, mem_texture = 4, mem_threadgroup_imageblock = 8, mem_object_data = 16 };
inline mem_flags operator|(mem_flags a, mem_flags b) { return mem_flags(int(a) | int(b)); }
enum thread_scope { thread_scope_thread, thread_scope_simdgroup, thread_scope_threadgroup, thread_scope_device };
template<typename T> struct atomic { T value; };
typedef atomic<int> atomic_int;
typedef atomic<uint> atomic_uint;
typedef atomic<bool> atomic_bool;
typedef atomic<float> atomic_float;
typedef atomic<ulong> atomic_ulong;
#define ANYPS5_ATOMIC_AS(AS) \
template<typename T, typename U> T atomic_fetch_add_explicit(volatile AS atomic<T>* a, U v, memory_order) { (void)a; return T(v); } \
template<typename T, typename U> T atomic_fetch_sub_explicit(volatile AS atomic<T>* a, U v, memory_order) { (void)a; return T(v); } \
template<typename T, typename U> T atomic_fetch_and_explicit(volatile AS atomic<T>* a, U v, memory_order) { (void)a; return T(v); } \
template<typename T, typename U> T atomic_fetch_or_explicit(volatile AS atomic<T>* a, U v, memory_order) { (void)a; return T(v); } \
template<typename T, typename U> T atomic_fetch_xor_explicit(volatile AS atomic<T>* a, U v, memory_order) { (void)a; return T(v); } \
template<typename T, typename U> T atomic_fetch_min_explicit(volatile AS atomic<T>* a, U v, memory_order) { (void)a; return T(v); } \
template<typename T, typename U> T atomic_fetch_max_explicit(volatile AS atomic<T>* a, U v, memory_order) { (void)a; return T(v); } \
template<typename T, typename U> T atomic_exchange_explicit(volatile AS atomic<T>* a, U v, memory_order) { (void)a; return T(v); } \
template<typename T> T atomic_load_explicit(volatile AS atomic<T>* a, memory_order) { (void)a; return T(0); } \
template<typename T, typename U> void atomic_store_explicit(volatile AS atomic<T>* a, U, memory_order) { (void)a; } \
template<typename T, typename U> bool atomic_compare_exchange_weak_explicit(volatile AS atomic<T>* a, thread T* e, U, memory_order, memory_order) { (void)a; (void)e; return true; } \
template<typename U> void atomic_max_explicit(volatile AS atomic<ulong>* a, U, memory_order) { (void)a; } \
template<typename U> void atomic_min_explicit(volatile AS atomic<ulong>* a, U, memory_order) { (void)a; }
ANYPS5_ATOMIC_AS(device) ANYPS5_ATOMIC_AS(threadgroup)
#undef ANYPS5_ATOMIC_AS
inline void threadgroup_barrier(mem_flags) {}
inline void simdgroup_barrier(mem_flags) {}
inline void atomic_thread_fence(mem_flags, memory_order, thread_scope = thread_scope_device) {}

// ---- SIMD-group and quad functions -----------------------------------------------------------
struct simd_vote {
    typedef ulong vote_t;
    vote_t v;
    constexpr explicit simd_vote(vote_t x = 0) : v(x) {}
    explicit operator vote_t() const { return v; }
    bool all() const { return true; }
    bool any() const { return true; }
};
inline simd_vote simd_ballot(bool) { return simd_vote(0); }
inline simd_vote simd_active_threads_mask() { return simd_vote(0); }
inline bool simd_is_first() { return true; }
inline bool simd_all(bool b) { return b; }
inline bool simd_any(bool b) { return b; }
inline bool quad_all(bool b) { return b; }
inline bool quad_any(bool b) { return b; }
#define ANYPS5_SIMD1(NAME) template<typename T> T NAME(T x) { return x; }
#define ANYPS5_SIMD2(NAME) template<typename T, typename L> T NAME(T x, L) { return x; }
ANYPS5_SIMD1(simd_sum) ANYPS5_SIMD1(simd_product) ANYPS5_SIMD1(simd_min) ANYPS5_SIMD1(simd_max) ANYPS5_SIMD1(simd_and) ANYPS5_SIMD1(simd_or) ANYPS5_SIMD1(simd_xor)
ANYPS5_SIMD1(simd_prefix_exclusive_sum) ANYPS5_SIMD1(simd_prefix_inclusive_sum) ANYPS5_SIMD1(simd_prefix_exclusive_product) ANYPS5_SIMD1(simd_prefix_inclusive_product)
ANYPS5_SIMD1(simd_broadcast_first)
ANYPS5_SIMD1(quad_sum) ANYPS5_SIMD1(quad_product) ANYPS5_SIMD1(quad_min) ANYPS5_SIMD1(quad_max) ANYPS5_SIMD1(quad_and) ANYPS5_SIMD1(quad_or) ANYPS5_SIMD1(quad_xor)
ANYPS5_SIMD1(quad_prefix_exclusive_sum) ANYPS5_SIMD1(quad_prefix_inclusive_sum) ANYPS5_SIMD1(quad_broadcast_first)
ANYPS5_SIMD2(simd_shuffle) ANYPS5_SIMD2(simd_shuffle_xor) ANYPS5_SIMD2(simd_shuffle_up) ANYPS5_SIMD2(simd_shuffle_down) ANYPS5_SIMD2(simd_broadcast)
ANYPS5_SIMD2(simd_shuffle_rotate_up) ANYPS5_SIMD2(simd_shuffle_rotate_down)
ANYPS5_SIMD2(quad_shuffle) ANYPS5_SIMD2(quad_shuffle_xor) ANYPS5_SIMD2(quad_shuffle_up) ANYPS5_SIMD2(quad_shuffle_down) ANYPS5_SIMD2(quad_broadcast)
#undef ANYPS5_SIMD1
#undef ANYPS5_SIMD2
template<typename T, typename L, typename F> T simd_shuffle_and_fill_up(T x, T, L, F) { return x; }
template<typename T, typename L, typename F> T simd_shuffle_and_fill_down(T x, T, L, F) { return x; }

// ---- fragment-stage functions ----------------------------------------------------------------
enum class interpolation { perspective, no_perspective };
template<typename T, interpolation I> struct interpolant {
    T value;
    T interpolate_at_center() const { return value; }
    T interpolate_at_centroid() const { return value; }
    T interpolate_at_sample(uint) const { return value; }
    T interpolate_at_offset(float2) const { return value; }
};
// MSL 3.2 coherence qualifier (not used at MSL 3.1, modelled so newer corpora parse).
#define coherent(x)
enum memory_coherence { memory_coherence_threadgroup, memory_coherence_device };
// Function attribute Metal's headers define for arguments that must be compile-time constants.
#define METAL_CONST_ARG(x)
inline void discard_fragment() {}
inline bool simd_is_helper_thread() { return false; }
inline float2 get_sample_position(uint) { return float2(0.0f); }
inline uint get_num_samples() { return 1u; }
template<typename T> bool is_null_texture(T) { return false; }

// ---- function constants (pre-pass gives declarations an initializer) -------------------------
#define is_function_constant_defined(x) ((void)(x), false)

// ---- mesh shading ----------------------------------------------------------------------------
enum class topology { point, line, triangle };
// Kernel parameters must have a complete non-template-dependent type in C++ for OpenCL, so the
// mesh object is one class and mesh<...> an alias of it (its parameters are not checked).
struct mesh_object {
    uint handle;
    template<typename V> void set_vertex(uint, V) const {}
    template<typename Q> void set_primitive(uint, Q) const {}
    void set_index(uint, uchar) const {}
    void set_primitive_count(uint) const {}
};
template<typename V, typename P, uint NV, uint NP, topology Topo> using mesh = mesh_object;
struct mesh_grid_properties { uint handle; void set_threadgroups_per_grid(uint3) const {} };

}  // namespace metal

using namespace metal;

#endif
"""

# C++ for OpenCL rejects entry-point parameters whose class template specialisation has not been
# instantiated yet (it checks the type before instantiating it). sizeof forces instantiation of each
# specialisation an entry point can take (class definitions only, so this stays cheap).
def complete_block():
    types = ["float", "half", "int", "uint", "short", "ushort", "char", "uchar", "long", "ulong", "bool"]
    lines = ["namespace metal { namespace detail_complete {"]
    n = 0
    def add(t):
        nonlocal n
        lines.append(f"static_assert(sizeof({t}) > 0, \"complete\");")
        n += 1
    for t in types:
        for k in (2, 3, 4):
            add(f"vec<{t}, {k}>")
        add(f"atomic<{t}>")
    for c in (2, 3, 4):
        for r in (2, 3, 4):
            add(f"matrix<float, {c}, {r}>")
            add(f"matrix<half, {c}, {r}>")
    textures = ["texture1d", "texture1d_array", "texture2d", "texture2d_array", "texture2d_ms", "texture2d_ms_array",
                "texture3d", "texturecube", "texturecube_array", "texture_buffer"]
    depths = ["depth2d", "depth2d_array", "depth2d_ms", "depth2d_ms_array", "depthcube", "depthcube_array"]
    for tex in textures:
        for t in ["float", "half", "int", "uint", "short", "ushort", "long", "ulong"]:
            for a in ["sample", "read", "write", "read_write"]:
                add(f"{tex}<{t}, access::{a}>")
    for tex in depths:
        for a in ["sample", "read", "write", "read_write"]:
            add(f"{tex}<float, access::{a}>")
    lines.append("} }")
    return "\n".join(lines)

COMPLETE = complete_block()

if __name__ == "__main__":
    main()
