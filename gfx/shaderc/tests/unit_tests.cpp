// Unit tests for anyps5-shaderc's core library: the MSL syntax pre-check (source rewrites and the
// clang run against the Metal shim), the argument-buffer struct parser, the SPIR-V reader and the
// Metal feature-gap scan. No test framework: each CHECK prints the failing expression and the run
// exits non-zero if any failed.
//
// Build-time configuration (tests/CMakeLists.txt):
//   ANYPS5_SHADERC_SHIM_DIR   shim directory (metal_stdlib, anyps5_msl_prelude.h)
//   ANYPS5_SHADERC_TEST_DIR   this directory (fixtures/)
//   ANYPS5_SHADERC_TEST_CLANG clang++ used for the syntax check
//   ANYPS5_SHADERC_TEST_WORK  scratch directory for generated files

#include "LowerFloat64.hpp"
#include "ShaderPipeline.hpp"
#include "SpirvScan.hpp"
#include "SyntaxCheck.hpp"

#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_checks = 0;
const char* g_current = "";

#define CHECK(expr)                                                                                  \
    do {                                                                                             \
        ++g_checks;                                                                                  \
        if (!(expr)) {                                                                               \
            ++g_failures;                                                                            \
            std::printf("FAIL [%s] %s:%d: %s\n", g_current, __FILE__, __LINE__, #expr);              \
        }                                                                                            \
    } while (0)

std::string ReadText(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void WriteText(const fs::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary);
    file << text;
}

std::size_t CountLines(const std::string& text) { return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')); }

bool Contains(const std::string& haystack, const std::string& needle) { return haystack.find(needle) != std::string::npos; }

std::vector<std::string> Lines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) out.push_back(line);
    return out;
}

fs::path WorkDir() {
    static const fs::path dir = [] {
        fs::path d = ANYPS5_SHADERC_TEST_WORK;
        fs::create_directories(d);
        return d;
    }();
    return dir;
}

shaderc::SyntaxCheckOptions CheckOptions() {
    shaderc::SyntaxCheckOptions options;
    options.clang = ANYPS5_SHADERC_TEST_CLANG;
    options.shimDirectory = ANYPS5_SHADERC_SHIM_DIR;
    return options;
}

// Writes `msl` to the work directory and runs the syntax check on it.
shaderc::SyntaxCheckResult CheckSource(const std::string& name, const std::string& msl) {
    const auto path = WorkDir() / (name + ".metal");
    WriteText(path, msl);
    return shaderc::CheckMslSyntax(path.string(), CheckOptions());
}

const char* const kMslHeader = "#include <metal_stdlib>\nusing namespace metal;\n";

// ---- PrepareMslForClang ---------------------------------------------------------------------

void TestPrepareEntryPoints() {
    const std::string msl = std::string(kMslHeader) +
        "[[mesh]] void m(uint i [[thread_index_in_threadgroup]]) {}\n"
        "[[object]]  void o() {}\n"
        "kernel void k() {}\n";
    const auto out = shaderc::PrepareMslForClang(msl);
    CHECK(Contains(out, "__kernel void m("));
    CHECK(Contains(out, "__kernel void o("));
    CHECK(Contains(out, "kernel void k("));
    CHECK(!Contains(out, "[[mesh]]"));
    CHECK(!Contains(out, "[[object]]"));
    CHECK(CountLines(out) == CountLines(msl));
}

void TestPrepareFunctionConstants() {
    const std::string msl =
        "constant uint ImageSlot [[function_constant(100)]];\n"
        "constant bool HasX [[function_constant(3)]];\n"
        "constant uint Already [[function_constant(4)]] = 7;\n"
        "constant uint Plain = 1;\n";
    const auto lines = Lines(shaderc::PrepareMslForClang(msl));
    CHECK(lines.size() == 4);
    CHECK(lines[0] == "const constant uint ImageSlot [[function_constant(100)]] = {};");
    CHECK(lines[1] == "const constant bool HasX [[function_constant(3)]] = {};");
    CHECK(lines[2] == "const constant uint Already [[function_constant(4)]] = 7;");
    CHECK(lines[3] == "const constant uint Plain = 1;");
}

// Program-scope scalar constants become const (constant expressions, as in MSL); arrays, vectors,
// aggregates and anything inside a function are left alone.
void TestPrepareProgramScopeConstants() {
    const std::string msl =
        "constant int Value = 2;\n"
        "constant float _16[2] = { 1.0, 2.0 };\n"
        "constant uint3 gl_WorkGroupSize [[maybe_unused]] = uint3(1u);\n"
        "constant const int AlreadyConst = 1;\n"
        "void f()\n"
        "{\n"
        "constant int Inner = 3;\n"
        "}\n";
    const auto lines = Lines(shaderc::PrepareMslForClang(msl));
    CHECK(lines.size() == 8);
    CHECK(lines[0] == "const constant int Value = 2;");
    CHECK(lines[1] == "constant float _16[2] = { 1.0, 2.0 };");
    CHECK(lines[2] == "constant uint3 gl_WorkGroupSize [[maybe_unused]] = uint3(1u);");
    CHECK(lines[3] == "constant const int AlreadyConst = 1;");
    CHECK(lines[6] == "constant int Inner = 3;");
}

// A spec-constant-sized array (SPIRV-Cross's spec-constant-block-size pattern) is accepted.
void TestAcceptsConstantArraySize() {
    const std::string msl = std::string(kMslHeader) +
        "constant int Value = 2;\n"
        "struct SpecConstArray { float4 samples[Value]; };\n"
        "kernel void k(device SpecConstArray& a [[buffer(0)]], uint gid [[thread_position_in_grid]]) { a.samples[gid % 2] = float4(0.0f); }\n";
    const auto result = CheckSource("const_array_size", msl);
    CHECK(result.ran && result.ok);
    if (!result.ok) std::printf("%s\n", result.output.c_str());
}

// SPIRV-Cross's integer sign() helper must not be ambiguous with the shim's (float-only) sign.
void TestIntegerSignHelperIsNotAmbiguous() {
    const std::string msl = std::string(kMslHeader) +
        "template<typename T, typename E = typename enable_if<is_integral<T>::value>::type>\n"
        "inline T sign(T x) { return select(select(select(x, T(0), x == T(0)), T(1), x > T(0)), T(-1), x < T(0)); }\n"
        "kernel void k(device int4* i [[buffer(0)]], device float4* f [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
        "{ i[gid] = sign(i[gid]); f[gid] = sign(f[gid]); i[gid].x = sign(i[gid].y); }\n";
    const auto result = CheckSource("int_sign", msl);
    CHECK(result.ran && result.ok);
    if (!result.ok) std::printf("%s\n", result.output.c_str());
}

// spvUnsafeArray's operator[] is overloaded on every MSL address space. The shim maps constant and
// object_data onto __global like device, so those overloads are blanked (with their bodies); the
// thread and threadgroup ones stay.
void TestPrepareDeduplicatesAddressSpaceOverloads() {
    const std::string msl =
        "template<typename T, size_t Num>\n"
        "struct spvUnsafeArray\n"
        "{\n"
        "    T elements[Num ? Num : 1];\n"
        "    thread T& operator [] (size_t pos) thread\n"
        "    {\n"
        "        return elements[pos];\n"
        "    }\n"
        "    device T& operator [] (size_t pos) device\n"
        "    {\n"
        "        return elements[pos];\n"
        "    }\n"
        "    constexpr const device T& operator [] (size_t pos) const device\n"
        "    {\n"
        "        return elements[pos];\n"
        "    }\n"
        "    constexpr const constant T& operator [] (size_t pos) const constant\n"
        "    {\n"
        "        return elements[pos];\n"
        "    }\n"
        "    object_data T& operator [] (size_t pos) object_data\n"
        "    {\n"
        "        return elements[pos];\n"
        "    }\n"
        "    threadgroup T& operator [] (size_t pos) threadgroup\n"
        "    {\n"
        "        return elements[pos];\n"
        "    }\n"
        "};\n";
    const auto out = shaderc::PrepareMslForClang(msl);
    const auto lines = Lines(out);
    CHECK(CountLines(out) == CountLines(msl));
    CHECK(lines.size() == 29);
    CHECK(lines[4] == "    thread T& operator [] (size_t pos) thread");
    CHECK(lines[8] == "    device T& operator [] (size_t pos) device");
    CHECK(lines[12] == "    constexpr const device T& operator [] (size_t pos) const device");
    // constant (identical to const device once mapped) and object_data (identical to device): blanked.
    for (int i = 16; i <= 23; ++i) CHECK(lines[static_cast<std::size_t>(i)].empty());
    CHECK(lines[24] == "    threadgroup T& operator [] (size_t pos) threadgroup");
    CHECK(lines[28] == "};");
    CHECK(!Contains(out, "const constant"));
    CHECK(!Contains(out, "object_data"));
}

// De-duplication is per scope: two structs with the same overload set each keep their own first one.
void TestPrepareDeduplicationIsPerScope() {
    const std::string body =
        "{\n"
        "    device int& at(int i) device\n"
        "    {\n"
        "        return v[i];\n"
        "    }\n"
        "    constant int& at(int i) constant\n"
        "    {\n"
        "        return v[i];\n"
        "    }\n"
        "    int v[4];\n"
        "};\n";
    const std::string msl = "struct A\n" + body + "struct B\n" + body;
    const auto lines = Lines(shaderc::PrepareMslForClang(msl));
    CHECK(lines.size() == 24);
    CHECK(lines[2] == "    device int& at(int i) device");
    CHECK(lines[6].empty());
    CHECK(lines[14] == "    device int& at(int i) device");
    CHECK(lines[18].empty());
    CHECK(lines[22] == "    int v[4];");
}

// A blanked free-function template overload takes its template head with it (a dangling head would
// attach to the next declaration); overloads whose template heads differ are kept.
void TestPrepareDedupBlanksTemplateHead() {
    const std::string msl =
        "template<typename Tex, typename Toff>\n"
        "inline float g(const device Tex& t, Toff o) METAL_CONST_ARG(o)\n"
        "{\n"
        "    return 0.0;\n"
        "}\n"
        "template<typename Tex, typename Toff>\n"
        "inline float g(const constant Tex& t, Toff o) METAL_CONST_ARG(o)\n"
        "{\n"
        "    return 0.0;\n"
        "}\n"
        "template<typename Tex, typename Toff, int N>\n"
        "inline float g(const constant Tex& t, Toff o) METAL_CONST_ARG(o)\n"
        "{\n"
        "    return 0.0;\n"
        "}\n";
    const auto lines = Lines(shaderc::PrepareMslForClang(msl));
    CHECK(lines.size() == 15);
    CHECK(lines[0] == "template<typename Tex, typename Toff>");
    for (int i = 5; i <= 9; ++i) CHECK(lines[static_cast<std::size_t>(i)].empty());
    CHECK(lines[10] == "template<typename Tex, typename Toff, int N>");
    CHECK(lines[11] == "inline float g(const constant Tex& t, Toff o) METAL_CONST_ARG(o)");
}

// Statements are never treated as declaration headers, and overloads with genuinely different
// parameter types are kept.
void TestPrepareLeavesStatementsAndDistinctOverloads() {
    const std::string msl =
        "void f(device int* p)\n"
        "{\n"
        "}\n"
        "void f(device float* p)\n"
        "{\n"
        "}\n"
        "void g(thread int& x, device int* p)\n"
        "{\n"
        "    if ((device int*)p != nullptr)\n"
        "    {\n"
        "    }\n"
        "    else if ((device int*)p != nullptr)\n"
        "    {\n"
        "    }\n"
        "    if ((device int*)p != nullptr)\n"
        "    {\n"
        "    }\n"
        "}\n";
    CHECK(shaderc::PrepareMslForClang(msl) == msl);
}

// SPIRV-Cross's overlay of an Aliased descriptor: the implied const of MSL's constant address
// space is spelled out so adding volatile to the pointee is not "casting away qualifiers".
void TestPrepareAliasOverlayCast() {
    const std::string line =
        "    constant auto &buffers_coherent = reinterpret_cast<volatile device _8* constant (&)[128]>(spvDescriptorSet0.buffers);\n";
    CHECK(shaderc::PrepareMslForClang(line) ==
          "    constant auto &buffers_coherent = reinterpret_cast<volatile device _8* const constant (&)[128]>(spvDescriptorSet0.buffers);\n");
    const std::string other = "    device int* p = reinterpret_cast<device int*>(q);\n";
    CHECK(shaderc::PrepareMslForClang(other) == other);
}

// Ternary operands are wrapped so clang's C++ for OpenCL accepts __private lvalue / prvalue mixes.
void TestWrapTernaryOperands() {
    CHECK(shaderc::WrapTernaryOperands("float3 q = c ? p.yzx : p;\n") ==
          "float3 q = c ? (__anyps5_prv{}, p.yzx) : (__anyps5_prv{}, p);\n");
    // Right-associative chains and nesting in either operand.
    CHECK(shaderc::WrapTernaryOperands("x = a ? b : c ? d : e;") ==
          "x = a ? (__anyps5_prv{}, b) : (__anyps5_prv{}, c ? (__anyps5_prv{}, d) : (__anyps5_prv{}, e));");
    CHECK(shaderc::WrapTernaryOperands("x = a ? b ? c : d : e;") ==
          "x = a ? (__anyps5_prv{}, b ? (__anyps5_prv{}, c) : (__anyps5_prv{}, d)) : (__anyps5_prv{}, e);");
    CHECK(shaderc::WrapTernaryOperands("float3 Q = xMajor ? P.yzx : (yMajor ? P.xzy : P);") ==
          "float3 Q = xMajor ? (__anyps5_prv{}, P.yzx) : (__anyps5_prv{}, (yMajor ? (__anyps5_prv{}, P.xzy) : (__anyps5_prv{}, P)));");
    // The last operand ends at a top-level comma or an unmatched bracket, not inside f(...) or a
    // template argument list; "::" is not a ternary colon.
    CHECK(shaderc::WrapTernaryOperands("f(c ? metal::abs(a) : vec<float, 2>(b, 1.0), d);") ==
          "f(c ? (__anyps5_prv{}, metal::abs(a)) : (__anyps5_prv{}, vec<float, 2>(b, 1.0)), d);");
    CHECK(shaderc::WrapTernaryOperands("return (det != 0.0f) ? (adj * (1.0f / det)) : m;") ==
          "return (det != 0.0f) ? (__anyps5_prv{}, (adj * (1.0f / det))) : (__anyps5_prv{}, m);");
    CHECK(shaderc::WrapTernaryOperands("a[i < n ? i : n] = b < c ? b : c;") ==
          "a[i < n ? (__anyps5_prv{}, i) : (__anyps5_prv{}, n)] = b < c ? (__anyps5_prv{}, b) : (__anyps5_prv{}, c);");
    // Comments, string literals and preprocessor lines are left alone; so are non-ternary colons.
    const std::string untouched =
        "#define PICK(c, a, b) ((c) ? (a) : (b))\n"
        "// is it? yes: no\n"
        "/* a ? b : c */\n"
        "static_assert(true, \"why? because: reasons\");\n"
        "switch (x) { case 1: break; default: break; }\n"
        "struct S : T { uint a : 4; };\n";
    CHECK(shaderc::WrapTernaryOperands(untouched) == untouched);
    // Line structure is preserved (clang's line numbers must match the .metal file).
    const std::string multi = "x = c\n    ? a\n    : b;\ny = 1;\n";
    const auto wrapped = shaderc::WrapTernaryOperands(multi);
    CHECK(CountLines(wrapped) == CountLines(multi));
    CHECK(Contains(wrapped, "? (__anyps5_prv{}, a)") && Contains(wrapped, ": (__anyps5_prv{}, b);"));
    // void operands (SPIRV-Cross discard checks) stay valid: the built-in comma applies to void.
    CHECK(shaderc::WrapTernaryOperands("(gl_HelperInvocation ? ((void)0) : bar.write(v, c));") ==
          "(gl_HelperInvocation ? (__anyps5_prv{}, ((void)0)) : (__anyps5_prv{}, bar.write(v, c)));");
}

// Valid MSL the shim rejected before the rewrite (CORPUS_RESULTS.md category A, ternary files).
void TestAcceptsVectorAndMatrixTernaries() {
    const std::string msl = std::string(kMslHeader) +
        "float2x2 inv(float2x2 m, float det)\n"
        "{\n"
        "    float2x2 adj = float2x2(float2(m[1][1], -m[0][1]), float2(-m[1][0], m[0][0]));\n"
        "    return (det != 0.0f) ? (adj * (1.0f / det)) : m;\n"
        "}\n"
        "kernel void k(device float4* out [[buffer(0)]], texture2d<float, access::write> img [[texture(0)]],\n"
        "              uint gid [[thread_position_in_grid]])\n"
        "{\n"
        "    (gid > 7u ? ((void)0) : img.write(float4(1.0), uint2(gid, 0u)));\n"
        "    float3 P = out[gid].xyz;\n"
        "    bool xMajor = P.x >= P.y;\n"
        "    bool yMajor = P.y >= P.z;\n"
        "    float3 Q = xMajor ? P.yzx : (yMajor ? P.xzy : P);\n"
        "    float4 v = gid > 3u ? out[gid] : float4(Q, 1.0);\n"
        "    float2x2 m = inv(float2x2(v.xy, v.zw), v.x);\n"
        "    out[gid] = gid == 0u ? v : float4(m[0], m[1]);\n"
        "}\n";
    const auto result = CheckSource("ternary_ok", msl);
    CHECK(result.ran);
    CHECK(result.ok);
    if (!result.ok) std::printf("%s\n", result.output.c_str());
}

// The rewrite must not hide real errors inside or between ternary operands.
void TestRejectsBadTernaries() {
    const std::string width = std::string(kMslHeader) +
        "kernel void k(device float4* out [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
        "{\n"
        "    float3 a = float3(1.0);\n"
        "    out[gid] = gid > 1u ? out[gid] : a;\n"
        "}\n";
    const auto r1 = CheckSource("ternary_width", width);
    CHECK(r1.ran);
    CHECK(!r1.ok);
    const std::string undeclared = std::string(kMslHeader) +
        "kernel void k(device float4* out [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
        "{\n"
        "    out[gid] = gid > 1u ? out[gid] : not_declared_anywhere;\n"
        "}\n";
    const auto r2 = CheckSource("ternary_undeclared", undeclared);
    CHECK(r2.ran);
    CHECK(!r2.ok);
    CHECK(Contains(r2.output, "not_declared_anywhere"));
}

// ---- CheckMslSyntax ---------------------------------------------------------------------------

// The SPIRV-Cross that Debian packages (1.4.304) emits mesh shaders that use gl_WorkGroupSize
// without declaring it; the fixture is its verbatim output for tests/spvasm/mesh_ngg_triangle.
// That bug is why shaderc pins SPIRV-Cross, and the syntax check must catch it.
void TestRejectsDebianSpirvCrossMeshOutput() {
    const fs::path fixture = fs::path(ANYPS5_SHADERC_TEST_DIR) / "fixtures" / "debian_1.4.304_mesh_ngg_triangle.metal";
    const auto source = ReadText(fixture);
    CHECK(!source.empty());
    // Guard the fixture itself: it uses gl_WorkGroupSize and never declares it.
    CHECK(Contains(source, "gl_WorkGroupSize.x"));
    CHECK(!Contains(source, "constant uint3 gl_WorkGroupSize"));
    CHECK(Contains(source, "[[mesh]] void"));
    const auto result = CheckSource("debian_mesh", source);
    CHECK(result.ran);
    CHECK(!result.ok);
    CHECK(Contains(result.output, "use of undeclared identifier 'gl_WorkGroupSize'"));
    // The rewritten source is kept next to the input so the diagnostics can be read.
    CHECK(fs::exists(WorkDir() / "debian_mesh.metal.syntax-check.cpp"));
}

// The pinned SPIRV-Cross output for the same module declares gl_WorkGroupSize and is accepted.
void TestAcceptsPinnedSpirvCrossMeshOutput() {
    const fs::path fixture = fs::path(ANYPS5_SHADERC_TEST_DIR) / "fixtures" / "pinned_300681bb_mesh_ngg_triangle.metal";
    const auto source = ReadText(fixture);
    CHECK(Contains(source, "constant uint3 gl_WorkGroupSize"));
    const auto result = CheckSource("pinned_mesh", source);
    CHECK(result.ran);
    CHECK(result.ok);
    if (!result.ok) std::printf("%s\n", result.output.c_str());
    // Removed on success.
    CHECK(!fs::exists(WorkDir() / "pinned_mesh.metal.syntax-check.cpp"));
}

void TestAcceptsValidKernel() {
    const std::string msl = std::string(kMslHeader) +
        "struct SSBO { float4 values[64]; uint count; };\n"
        "kernel void k(device SSBO& buf [[buffer(0)]], texture2d<float, access::read_write> img [[texture(0)]],\n"
        "              uint3 gid [[thread_position_in_grid]])\n"
        "{\n"
        "    float4 v = buf.values[gid.x];\n"
        "    v.xy = v.yx * 2.0;\n"
        "    float d = dot(v.xyz, float3(1.0));\n"
        "    img.write(float4(d), gid.xy);\n"
        "    buf.values[gid.x] = clamp(v, float4(0.0), float4(1.0));\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "}\n";
    const auto result = CheckSource("valid_kernel", msl);
    CHECK(result.ran);
    CHECK(result.ok);
    if (!result.ok) std::printf("%s\n", result.output.c_str());
}

void TestRejectsUndeclaredIdentifier() {
    const std::string msl = std::string(kMslHeader) +
        "kernel void k(device float* out [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
        "{\n"
        "    out[gid] = not_declared_anywhere;\n"
        "}\n";
    const auto result = CheckSource("undeclared", msl);
    CHECK(result.ran);
    CHECK(!result.ok);
    CHECK(Contains(result.output, "not_declared_anywhere"));
}

void TestRejectsWrongArity() {
    const std::string msl = std::string(kMslHeader) +
        "kernel void k(device float4* out [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
        "{\n"
        "    out[gid] = float4(dot(out[gid]));\n"
        "}\n";
    const auto result = CheckSource("arity", msl);
    CHECK(result.ran);
    CHECK(!result.ok);
}

void TestRejectsMissingReturn() {
    const std::string msl = std::string(kMslHeader) +
        "float helper(float x) { if (x > 0.0) return x; }\n"
        "kernel void k(device float* out [[buffer(0)]], uint gid [[thread_position_in_grid]]) { out[gid] = helper(out[gid]); }\n";
    const auto result = CheckSource("noreturn", msl);
    CHECK(result.ran);
    CHECK(!result.ok);
}

// Wrong vector widths are type errors (no implicit float3 -> float4).
void TestRejectsVectorWidthMismatch() {
    const std::string msl = std::string(kMslHeader) +
        "kernel void k(device float4* out [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
        "{\n"
        "    float3 a = float3(1.0);\n"
        "    out[gid] = a;\n"
        "}\n";
    const auto result = CheckSource("width", msl);
    CHECK(result.ran);
    CHECK(!result.ok);
}

void TestReportsMissingClang() {
    auto options = CheckOptions();
    options.clang = "/nonexistent/clang++-for-anyps5-test";
    const auto path = WorkDir() / "missing_clang.metal";
    WriteText(path, std::string(kMslHeader) + "kernel void k() {}\n");
    const auto result = shaderc::CheckMslSyntax(path.string(), options);
    CHECK(!result.ran);
    CHECK(!result.ok);
    CHECK(Contains(result.output, "cannot start"));
}

void TestReportsUnreadableInput() {
    const auto result = shaderc::CheckMslSyntax((WorkDir() / "does_not_exist.metal").string(), CheckOptions());
    CHECK(!result.ran);
    CHECK(!result.ok);
    CHECK(Contains(result.output, "cannot read"));
}

// ---- ParseArgumentStruct ----------------------------------------------------------------------

void TestParseArgumentStruct() {
    const std::string msl =
        "struct spvDescriptorSetBuffer01 { device int* wrong [[id(0)]]; };\n"
        "struct spvDescriptorSetBuffer0\n"
        "{\n"
        "    device Words* Buffers [[id(0)]][128];\n"
        "    array<texture2d<float>, 64> SampledFloat2D [[id(128)]];\n"
        "    array<sampler, 32> Samplers [[id(192)]];\n"
        "    device ShaderDataBlock* ShaderData [[id(224)]];\n"
        "    constant uint* spvBufferSizes [[id(225)]];\n"
        "};\n";
    std::string error;
    const auto members = shaderc::ParseArgumentStruct(msl, 0, error);
    CHECK(members.has_value());
    if (!members) {
        std::printf("    %s\n", error.c_str());
        return;
    }
    CHECK(members->size() == 5);
    if (members->size() != 5) return;
    CHECK((*members)[0].name == "Buffers" && (*members)[0].type == "device Words*");
    CHECK((*members)[0].id == 0 && (*members)[0].count == 128 && (*members)[0].eightByteElement);
    CHECK((*members)[1].name == "SampledFloat2D" && (*members)[1].id == 128 && (*members)[1].count == 64);
    CHECK((*members)[1].eightByteElement);
    CHECK((*members)[2].name == "Samplers" && (*members)[2].count == 32 && (*members)[2].eightByteElement);
    CHECK((*members)[3].name == "ShaderData" && (*members)[3].count == 1 && (*members)[3].id == 224);
    CHECK((*members)[4].name == "spvBufferSizes" && (*members)[4].eightByteElement);
}

// SPIRV-Cross writes Aliased descriptors sharing a binding (AnyPS5: buffers, buffers_u8,
// buffers_coherent, buffers_u64 at the Buffers binding) as "// Overlapping binding:" comments.
// They used to be parsed as members with a duplicate [[id]], failing every such shader.
void TestParseArgumentStructOverlappingBindings() {
    const std::string msl =
        "struct spvDescriptorSetBuffer0\n"
        "{\n"
        "    device _8* buffers [[id(0)]][128];\n"
        "    // Overlapping binding: volatile device _8* buffers_coherent [[id(0)]][128];\n"
        "    // Overlapping binding: device _10* buffers_u8 [[id(0)]][128];\n"
        "    // an ordinary comment; with [[id(7)]]\n"
        "    volatile device _8* gds [[id(128)]];\n"
        "};\n";
    std::string error;
    const auto members = shaderc::ParseArgumentStruct(msl, 0, error);
    CHECK(members.has_value());
    if (!members) {
        std::printf("    %s\n", error.c_str());
        return;
    }
    CHECK(members->size() == 4);
    if (members->size() != 4) return;
    CHECK(!(*members)[0].alias && (*members)[0].name == "buffers" && (*members)[0].count == 128);
    CHECK((*members)[1].alias && (*members)[1].name == "buffers_coherent" && (*members)[1].id == 0 && (*members)[1].count == 128);
    CHECK((*members)[1].type == "volatile device _8*" && (*members)[1].eightByteElement);
    CHECK((*members)[2].alias && (*members)[2].name == "buffers_u8" && (*members)[2].id == 0);
    CHECK(!(*members)[3].alias && (*members)[3].name == "gds" && (*members)[3].id == 128);
}

void TestParseArgumentStructErrors() {
    std::string error;
    CHECK(!shaderc::ParseArgumentStruct("struct Other {};\n", 0, error).has_value());
    CHECK(Contains(error, "no struct spvDescriptorSetBuffer0"));
    error.clear();
    CHECK(!shaderc::ParseArgumentStruct("struct spvDescriptorSetBuffer1\n{\n    device int* p;\n};\n", 1, error).has_value());
    CHECK(Contains(error, "without [[id(n)]]"));
    error.clear();
    CHECK(!shaderc::ParseArgumentStruct("struct spvDescriptorSetBuffer0\n{\n    device int* p [[id(0)]] junk;\n};\n", 0, error).has_value());
    CHECK(Contains(error, "unexpected text after [[id]]"));
}

// A non-pointer, non-handle member (an inline uint) is not an 8-byte tier-2 element.
void TestParseArgumentStructFlagsInlineData() {
    std::string error;
    const auto members = shaderc::ParseArgumentStruct("struct spvDescriptorSetBuffer0\n{\n    uint4 inlineData [[id(0)]];\n};\n", 0, error);
    CHECK(members.has_value());
    if (members && members->size() == 1) CHECK(!(*members)[0].eightByteElement);
}

// ---- ReadSpirvFile and ScanSpirv --------------------------------------------------------------

std::uint32_t Op(spv::Op op, std::uint32_t wordCount) { return (wordCount << 16) | static_cast<std::uint32_t>(op); }

std::vector<std::uint32_t> ModuleWithCapabilities(std::initializer_list<spv::Capability> caps) {
    std::vector<std::uint32_t> words = {spv::MagicNumber, 0x00010600u, 0u, 8u, 0u};
    for (const auto cap : caps) {
        words.push_back(Op(spv::OpCapability, 2));
        words.push_back(static_cast<std::uint32_t>(cap));
    }
    words.push_back(Op(spv::OpMemoryModel, 3));
    words.push_back(spv::AddressingModelLogical);
    words.push_back(spv::MemoryModelGLSL450);
    return words;
}

bool HasGap(const shaderc::ScanResult& scan, const std::string& code) {
    return std::any_of(scan.gaps.begin(), scan.gaps.end(), [&](const auto& g) { return g.code == code; });
}

void TestReadSpirvFile() {
    const auto words = ModuleWithCapabilities({spv::CapabilityShader});
    const auto good = WorkDir() / "good.spv";
    {
        std::ofstream f(good, std::ios::binary);
        f.write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size() * 4));
    }
    std::string error;
    const auto read = shaderc::ReadSpirvFile(good.string(), error);
    CHECK(read.has_value() && *read == words);

    // Byte-swapped modules are normalised.
    auto swapped = words;
    for (auto& w : swapped) w = __builtin_bswap32(w);
    const auto swappedPath = WorkDir() / "swapped.spv";
    {
        std::ofstream f(swappedPath, std::ios::binary);
        f.write(reinterpret_cast<const char*>(swapped.data()), static_cast<std::streamsize>(swapped.size() * 4));
    }
    const auto readSwapped = shaderc::ReadSpirvFile(swappedPath.string(), error);
    CHECK(readSwapped.has_value() && *readSwapped == words);

    const auto odd = WorkDir() / "odd.spv";
    WriteText(odd, "abcde");
    error.clear();
    CHECK(!shaderc::ReadSpirvFile(odd.string(), error).has_value());
    CHECK(Contains(error, "not a non-zero multiple of 4"));
    error.clear();
    CHECK(!shaderc::ReadSpirvFile((WorkDir() / "absent.spv").string(), error).has_value());
    CHECK(Contains(error, "cannot open"));
}

void TestScanCapabilityGaps() {
    const auto plain = shaderc::ScanSpirv(ModuleWithCapabilities({spv::CapabilityShader}));
    CHECK(plain.wellFormed);
    CHECK(plain.gaps.empty());
    CHECK(plain.version == 0x00010600u);
    CHECK(std::find(plain.capabilities.begin(), plain.capabilities.end(), spv::CapabilityShader) != plain.capabilities.end());

    CHECK(HasGap(shaderc::ScanSpirv(ModuleWithCapabilities({spv::CapabilityShader, spv::CapabilityFloat64})), "float64"));
    CHECK(HasGap(shaderc::ScanSpirv(ModuleWithCapabilities({spv::CapabilityShader, spv::CapabilityGeometry})), "geometry-stage"));
    CHECK(HasGap(shaderc::ScanSpirv(ModuleWithCapabilities({spv::CapabilityShader, spv::CapabilityShaderClockKHR})), "shader-clock"));
}

void TestScanRejectsMalformed() {
    auto words = ModuleWithCapabilities({spv::CapabilityShader});
    words.push_back(Op(spv::OpCapability, 5));  // claims 5 words, stream ends after 1
    const auto truncated = shaderc::ScanSpirv(words);
    CHECK(!truncated.wellFormed);
    CHECK(!truncated.error.empty());

    std::vector<std::uint32_t> badMagic = ModuleWithCapabilities({spv::CapabilityShader});
    badMagic[0] = 0x12345678u;
    CHECK(!shaderc::ScanSpirv(badMagic).wellFormed);

    std::vector<std::uint32_t> zeroCount = ModuleWithCapabilities({spv::CapabilityShader});
    zeroCount.push_back(0u);  // word count 0 would loop forever if accepted
    CHECK(!shaderc::ScanSpirv(zeroCount).wellFormed);

    CHECK(!shaderc::ScanSpirv(std::vector<std::uint32_t>{spv::MagicNumber, 0x00010600u}).wellFormed);
}

void TestFloat64LoweringApi() {
    // No 64-bit float: nothing to lower.
    const auto plain = ModuleWithCapabilities({spv::CapabilityShader});
    CHECK(!shaderc::UsesFloat64(plain));
    const auto none = shaderc::LowerFloat64(plain);
    CHECK(!none.lowered && none.error.empty() && none.words.empty());

    // The capability without any double type: the capability is dropped, nothing else changes.
    const auto capOnly = ModuleWithCapabilities({spv::CapabilityShader, spv::CapabilityFloat64});
    CHECK(shaderc::UsesFloat64(capOnly));
    const auto dropped = shaderc::LowerFloat64(capOnly);
    CHECK(dropped.lowered && dropped.error.empty() && dropped.functions.empty());
    CHECK(!HasGap(shaderc::ScanSpirv(dropped.words), "float64"));
    CHECK(dropped.words.size() == capOnly.size() - 2);

    // Splice: stubs are replaced by the library; a missing stub is an error, not a silent pass.
    const std::string msl =
        "#include <metal_stdlib>\nusing namespace metal;\n\n"
        "static inline __attribute__((always_inline))\nulong anyps5_sf64_add(thread const ulong& a, thread const ulong& b)\n{\n    return 0ul;\n}\n\n"
        "kernel void k(device ulong* p [[buffer(0)]])\n{\n    p[0] = anyps5_sf64_add(p[0], p[1]);\n}\n";
    std::string spliced = msl;
    std::string error;
    CHECK(shaderc::SpliceSoftF64(spliced, {"anyps5_sf64_add"}, error));
    CHECK(spliced.find("return 0ul;") == std::string::npos);
    CHECK(spliced.find("thread const ulong& a") == std::string::npos);
    CHECK(spliced.find("SF64_FN SF64_U64 anyps5_sf64_add(SF64_U64 a, SF64_U64 b)") != std::string::npos);
    CHECK(spliced.find("p[0] = anyps5_sf64_add(p[0], p[1]);") != std::string::npos);
    CHECK(spliced.find("using namespace metal;\n\n// ---- anyps5 soft-f64 library") != std::string::npos);
    std::string missing = msl;
    CHECK(!shaderc::SpliceSoftF64(missing, {"anyps5_sf64_mul"}, error));
    CHECK(error.find("anyps5_sf64_mul") != std::string::npos);
    CHECK(shaderc::SoftF64Library().find("#ifndef ANYPS5_SOFTF64_H") != std::string::npos);
}

struct TestCase {
    const char* name;
    std::function<void()> run;
};

}  // namespace

int main() {
    const std::vector<TestCase> tests = {
        {"float64_lowering_api", TestFloat64LoweringApi},
        {"prepare_entry_points", TestPrepareEntryPoints},
        {"prepare_function_constants", TestPrepareFunctionConstants},
        {"prepare_program_scope_constants", TestPrepareProgramScopeConstants},
        {"syntax_accepts_constant_array_size", TestAcceptsConstantArraySize},
        {"syntax_integer_sign_helper_not_ambiguous", TestIntegerSignHelperIsNotAmbiguous},
        {"prepare_dedup_address_space_overloads", TestPrepareDeduplicatesAddressSpaceOverloads},
        {"prepare_dedup_per_scope", TestPrepareDeduplicationIsPerScope},
        {"prepare_dedup_blanks_template_head", TestPrepareDedupBlanksTemplateHead},
        {"prepare_leaves_statements", TestPrepareLeavesStatementsAndDistinctOverloads},
        {"prepare_alias_overlay_cast", TestPrepareAliasOverlayCast},
        {"prepare_wrap_ternary_operands", TestWrapTernaryOperands},
        {"syntax_accepts_vector_matrix_ternaries", TestAcceptsVectorAndMatrixTernaries},
        {"syntax_rejects_bad_ternaries", TestRejectsBadTernaries},
        {"syntax_rejects_debian_spirv_cross_mesh", TestRejectsDebianSpirvCrossMeshOutput},
        {"syntax_accepts_pinned_spirv_cross_mesh", TestAcceptsPinnedSpirvCrossMeshOutput},
        {"syntax_accepts_valid_kernel", TestAcceptsValidKernel},
        {"syntax_rejects_undeclared_identifier", TestRejectsUndeclaredIdentifier},
        {"syntax_rejects_wrong_arity", TestRejectsWrongArity},
        {"syntax_rejects_missing_return", TestRejectsMissingReturn},
        {"syntax_rejects_vector_width_mismatch", TestRejectsVectorWidthMismatch},
        {"syntax_reports_missing_clang", TestReportsMissingClang},
        {"syntax_reports_unreadable_input", TestReportsUnreadableInput},
        {"parse_argument_struct", TestParseArgumentStruct},
        {"parse_argument_struct_overlapping_bindings", TestParseArgumentStructOverlappingBindings},
        {"parse_argument_struct_errors", TestParseArgumentStructErrors},
        {"parse_argument_struct_inline_data", TestParseArgumentStructFlagsInlineData},
        {"read_spirv_file", TestReadSpirvFile},
        {"scan_capability_gaps", TestScanCapabilityGaps},
        {"scan_rejects_malformed", TestScanRejectsMalformed},
    };
    for (const auto& test : tests) {
        g_current = test.name;
        const int before = g_failures;
        test.run();
        std::printf("%s %s\n", g_failures == before ? "PASS" : "FAIL", test.name);
    }
    std::printf("%zu test(s), %d check(s), %d failed check(s)\n", tests.size(), g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
