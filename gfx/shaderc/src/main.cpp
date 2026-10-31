// anyps5-shaderc: offline SPIR-V -> MSL pipeline for the native Metal backend.
//
//   anyps5-shaderc [options] <file.spv | directory>...
//
// For every module: spirv-val, Metal feature-gap scan, SPIRV-Cross (MSL 3.1, macOS, argument
// buffers tier 2, MslAbi.hpp binding ABI), argument-buffer layout check, then an optional
// clang -fsyntax-only pre-check against the Metal stdlib shim. Writes <out>/<stem>.metal and
// <out>/<stem>.json (reflection) and prints one line per module. Exit status 0 only when every
// module (or every expectation, with --expect-gap) holds.
#include "Json.hpp"
#include "ShaderPipeline.hpp"
#include "SyntaxCheck.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifndef ANYPS5_SHADERC_SHIM_DIR
#define ANYPS5_SHADERC_SHIM_DIR ""
#endif

namespace fs = std::filesystem;

namespace {

void Usage() {
    std::fprintf(stderr,
        "usage: anyps5-shaderc [options] <file.spv | directory>...\n"
        "  -o, --out-dir DIR          output directory (required)\n"
        "  --target-env ENV           spirv-val environment (default vulkan1.3)\n"
        "  --scalar-block-layout      spirv-val: allow scalar block layout\n"
        "  --relax-block-layout       spirv-val: relaxed block layout\n"
        "  --uniform-buffer-standard-layout\n"
        "  --workgroup-scalar-block-layout\n"
        "  --entry-prefix P           MSL entry name = P + file stem (default anyps5_)\n"
        "  --fixup-clipspace          rewrite -1..1 clip-space depth to 0..1\n"
        "  --no-syntax-check          skip clang -fsyntax-only\n"
        "  --clang PATH               clang++ used for the syntax check (default $ANYPS5_CLANG or clang++)\n"
        "  --shim DIR                 Metal stdlib shim directory\n"
        "  --expect-gap CODE          the module must be refused with Metal gap CODE\n"
        "  --expect-fail PHASE        the module must fail in PHASE (parse, spirv-val, spirv-cross, layout, syntax)\n"
        "  --summary FILE             write a JSON-lines summary\n"
        "  --check-msl                inputs are .metal files: run only the syntax check\n"
        "                             (with --expect-fail syntax: each must be rejected)\n");
}

std::string Sanitize(const std::string& text) {
    std::string out;
    for (const char c : text) out.push_back(std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
    if (out.empty() || std::isdigit(static_cast<unsigned char>(out[0]))) out.insert(out.begin(), '_');
    return out;
}

bool WriteFile(const fs::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary);
    file << text;
    return static_cast<bool>(file);
}

}

int main(int argc, char** argv) {
    shaderc::ValidateOptions validate;
    shaderc::ConvertOptions convert;
    shaderc::SyntaxCheckOptions syntax;
    syntax.shimDirectory = ANYPS5_SHADERC_SHIM_DIR;
    if (const char* clang = std::getenv("ANYPS5_CLANG")) syntax.clang = clang;
    std::string outDir;
    std::string entryPrefix = "anyps5_";
    std::string expectGap;
    std::string expectFail;
    std::string summaryPath;
    bool syntaxCheck = true;
    bool checkMslOnly = false;
    std::vector<std::string> inputs;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "-o" || arg == "--out-dir") outDir = value("--out-dir");
        else if (arg == "--target-env") validate.targetEnv = value("--target-env");
        else if (arg == "--scalar-block-layout") validate.scalarBlockLayout = true;
        else if (arg == "--relax-block-layout") validate.relaxBlockLayout = true;
        else if (arg == "--uniform-buffer-standard-layout") validate.uniformBufferStandardLayout = true;
        else if (arg == "--workgroup-scalar-block-layout") validate.workgroupScalarBlockLayout = true;
        else if (arg == "--entry-prefix") entryPrefix = value("--entry-prefix");
        else if (arg == "--fixup-clipspace") convert.fixupClipSpaceDepth = true;
        else if (arg == "--no-syntax-check") syntaxCheck = false;
        else if (arg == "--clang") syntax.clang = value("--clang");
        else if (arg == "--shim") syntax.shimDirectory = value("--shim");
        else if (arg == "--expect-gap") expectGap = value("--expect-gap");
        else if (arg == "--expect-fail") expectFail = value("--expect-fail");
        else if (arg == "--summary") summaryPath = value("--summary");
        else if (arg == "--check-msl") checkMslOnly = true;
        else if (arg == "-h" || arg == "--help") { Usage(); return 0; }
        else if (!arg.empty() && arg[0] == '-') { std::fprintf(stderr, "unknown option %s\n", arg.c_str()); Usage(); return 2; }
        else inputs.push_back(arg);
    }
    if (checkMslOnly) {
        if (inputs.empty() || syntax.shimDirectory.empty()) {
            Usage();
            return 2;
        }
        const bool expectReject = expectFail == "syntax";
        int failures = 0;
        for (const auto& input : inputs) {
            const auto check = shaderc::CheckMslSyntax(input, syntax);
            const bool accepted = check.ran && check.ok;
            const bool pass = check.ran && (expectReject ? !accepted : accepted);
            std::printf("%-6s %s %s\n", pass ? "PASS" : "FAIL", input.c_str(), accepted ? "accepted" : "rejected");
            if (!pass || (expectReject && accepted)) std::printf("%s", check.output.c_str());
            if (!pass) ++failures;
        }
        std::printf("%zu file(s), %d failure(s)\n", inputs.size(), failures);
        return failures == 0 ? 0 : 1;
    }
    if (outDir.empty() || inputs.empty()) {
        Usage();
        return 2;
    }
    if (syntaxCheck && syntax.shimDirectory.empty()) {
        std::fprintf(stderr, "no shim directory configured; pass --shim or --no-syntax-check\n");
        return 2;
    }
    std::vector<fs::path> files;
    for (const auto& input : inputs) {
        if (fs::is_directory(input)) {
            for (const auto& entry : fs::recursive_directory_iterator(input)) {
                if (entry.is_regular_file() && entry.path().extension() == ".spv") files.push_back(entry.path());
            }
        } else {
            files.emplace_back(input);
        }
    }
    std::sort(files.begin(), files.end());
    std::error_code ec;
    fs::create_directories(outDir, ec);

    std::string summary;
    int failures = 0;
    for (const auto& file : files) {
        const auto stem = Sanitize(file.stem().string());
        std::string readError;
        const auto words = shaderc::ReadSpirvFile(file.string(), readError);
        shaderc::ShaderResult result;
        result.source = file.string();
        if (!words) {
            result.diagnostics.push_back({"parse", "", readError});
        } else {
            convert.entryName = entryPrefix + stem;
            result = shaderc::CompileToMsl(*words, file.string(), validate, convert);
        }
        const auto mslPath = fs::path(outDir) / (stem + ".metal");
        // MSL is written whenever SPIRV-Cross produced it (also when a later check failed), so a
        // failure can be inspected; only ok modules go on to the syntax check and the metallib.
        if (!result.msl.empty()) {
            if (!WriteFile(mslPath, result.msl)) {
                result.ok = false;
                result.diagnostics.push_back({"layout", "", "cannot write " + mslPath.string()});
            }
        }
        if (result.ok && syntaxCheck) {
            const auto check = shaderc::CheckMslSyntax(mslPath.string(), syntax);
            if (!check.ran || !check.ok) {
                result.ok = false;
                result.diagnostics.push_back({"syntax", "", check.output});
            }
        }
        WriteFile(fs::path(outDir) / (stem + ".json"), shaderc::ReflectionJson(result));

        bool pass = result.ok;
        std::string verdict = result.ok ? "ok" : "FAIL";
        if (!expectGap.empty()) {
            pass = !result.ok && std::any_of(result.diagnostics.begin(), result.diagnostics.end(), [&](const auto& d) { return d.phase == "metal-gap" && d.code == expectGap; });
            verdict = pass ? "refused as expected (" + expectGap + ")" : "EXPECTED GAP " + expectGap + " NOT REPORTED";
        } else if (!expectFail.empty()) {
            pass = !result.ok && std::any_of(result.diagnostics.begin(), result.diagnostics.end(), [&](const auto& d) { return d.phase == expectFail; });
            verdict = pass ? "failed as expected (" + expectFail + ")" : "EXPECTED FAILURE IN " + expectFail + " NOT SEEN";
        }
        std::printf("%-6s %s [%s] %s\n", pass ? "PASS" : "FAIL", file.string().c_str(), result.stage.c_str(), verdict.c_str());
        if (!pass || !result.ok) {
            for (const auto& d : result.diagnostics) std::printf("    %s%s%s: %s\n", d.phase.c_str(), d.code.empty() ? "" : "/", d.code.c_str(), d.message.c_str());
        }
        if (!pass) ++failures;
        summary += "{\"source\":" + shaderc::json::Quote(file.string()) + ",\"pass\":" + (pass ? "true" : "false") + ",\"ok\":" + (result.ok ? "true" : "false") + "}\n";
    }
    if (!summaryPath.empty()) WriteFile(summaryPath, summary);
    std::printf("%zu module(s), %d failure(s)\n", files.size(), failures);
    return failures == 0 ? 0 : 1;
}
