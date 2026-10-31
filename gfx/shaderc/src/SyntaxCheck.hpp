// Sandbox-side MSL syntax pre-check: clang -fsyntax-only over the MSL with a Metal stdlib shim.
// Not a substitute for `xcrun metal` (address spaces and Metal-only rules are not modelled);
// it catches undeclared identifiers, wrong arities and type errors before the Mac build.
#ifndef ANYPS5_GFX_SHADERC_SYNTAXCHECK_HPP
#define ANYPS5_GFX_SHADERC_SYNTAXCHECK_HPP

#include <string>

namespace shaderc {

struct SyntaxCheckOptions {
    std::string clang = "clang++";
    std::string shimDirectory;  // contains metal_stdlib, simd/simd.h, metal_atomic, ...
};

struct SyntaxCheckResult {
    bool ran = false;   // false: clang could not be started
    bool ok = false;
    std::string output; // clang diagnostics
};

SyntaxCheckResult CheckMslSyntax(const std::string& mslPath, const SyntaxCheckOptions& options);

// Source rewrites the check makes before clang sees the MSL (the line count is preserved, so
// clang's line numbers match the .metal file):
//  - "[[mesh]] void" / "[[object]] void" entry points become "__kernel void" (C++ for OpenCL only
//    allows __local, i.e. threadgroup, variables inside kernel functions);
//  - "constant T name [[function_constant(N)]];" gets "= {}" (C++ for OpenCL requires program-scope
//    variables to be initialised; Metal fills them at pipeline creation);
//  - a program-scope scalar "constant T name ..." becomes "const constant T name ..." (MSL treats
//    it as a constant expression; the shim's constant is __global, which is not);
//  - a member function overload that differs from an earlier one in the same scope only by address
//    spaces the shim maps together (constant/object_data/device, ray_data/thread,
//    threadgroup_imageblock/threadgroup) is blanked with its body and its template head, since it
//    would be a redeclaration;
//  - "reinterpret_cast<... constant (&)[N]>" (SPIRV-Cross's overlay of an Aliased descriptor in an
//    argument buffer) gets "const constant (&)": MSL's constant address space is read-only, the
//    shim's __global is not, so adding volatile to the pointee looked like casting away qualifiers;
//  - both result operands X of every conditional operator become (__anyps5_prv{}, X) (see
//    WrapTernaryOperands).
std::string PrepareMslForClang(const std::string& msl);

// Rewrites "c ? a : b" to "c ? (__anyps5_prv{}, a) : (__anyps5_prv{}, b)". The prelude defines
// `struct __anyps5_prv {}` and `template<typename T> constexpr T operator,(__anyps5_prv, T v)`.
// This works around a clang C++-for-OpenCL bug: a `__private` class lvalue and a class prvalue
// have no common type, so valid MSL such as `float3 q = c ? p.yzx : p;` or
// `return c ? m * s : m;` (vectors and matrices are classes in the shim) was rejected. The comma
// overload passes each operand by value, making both prvalues of their own type; a void operand
// (SPIRV-Cross discard checks: `c ? ((void)0) : tex.write(...)`) uses the built-in comma and stays
// void. Type mismatches between the operands are still errors. Accepted that xcrun metal may
// reject: a ternary between a device/threadgroup class lvalue and a thread one, and assignment to
// a ternary of prvalues (the shim's vectors are classes, so assigning to any vector prvalue was
// already accepted). Both are left to xcrun metal (GFX-MAC-XCRUN). Text and line structure are
// otherwise unchanged; comments, literals and preprocessor lines are not touched.
std::string WrapTernaryOperands(const std::string& msl);

}

#endif
