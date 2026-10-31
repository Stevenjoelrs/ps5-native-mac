#include "SyntaxCheck.hpp"

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <array>
#include <fstream>
#include <iterator>
#include <regex>
#include <sstream>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

extern char** environ;

namespace shaderc {

namespace {

// The shim maps MSL's address spaces onto C++ for OpenCL's five: constant and object_data become
// __global like device, ray_data becomes __private like thread, threadgroup_imageblock becomes
// __local like threadgroup. Returns the line with every address space replaced by its shim class.
std::string NormalizeAddressSpaces(const std::string& line) {
    static const std::regex constantOrObject(R"(\b(constant|object_data|device)\b)");
    static const std::regex privateLike(R"(\b(ray_data|thread)\b)");
    static const std::regex localLike(R"(\b(threadgroup_imageblock|threadgroup)\b)");
    std::string out = std::regex_replace(line, constantOrObject, "AS_GLOBAL");
    out = std::regex_replace(out, privateLike, "AS_PRIVATE");
    return std::regex_replace(out, localLike, "AS_LOCAL");
}

int BraceDelta(const std::string& line) {
    int delta = 0;
    for (const char c : line) {
        if (c == '{') ++delta;
        else if (c == '}') --delta;
    }
    return delta;
}

// Marks the characters of `text` that are code: not inside a comment, a string or character
// literal, or a preprocessor line (with its backslash continuations).
std::vector<char> CodeMask(const std::string& text) {
    std::vector<char> code(text.size(), 1);
    enum class State { Code, LineComment, BlockComment, String, Char, Preprocessor } state = State::Code;
    bool lineStart = true;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        switch (state) {
            case State::Code:
                if (c == '/' && next == '/') state = State::LineComment;
                else if (c == '/' && next == '*') { state = State::BlockComment; code[i] = 0; ++i; }
                else if (c == '"') state = State::String;
                else if (c == '\'') state = State::Char;
                else if (c == '#' && lineStart) state = State::Preprocessor;
                break;
            case State::LineComment:
                if (c == '\n') state = State::Code;
                break;
            case State::Preprocessor:
                if (c == '\\' && next == '\n') { code[i] = 0; ++i; }
                else if (c == '\n') state = State::Code;
                break;
            case State::BlockComment:
                if (c == '*' && next == '/') { code[i] = 0; ++i; state = State::Code; code[i] = 0; continue; }
                break;
            case State::String:
            case State::Char:
                if (c == '\\') { code[i] = 0; ++i; }
                else if (c == (state == State::String ? '"' : '\'')) { code[i] = 0; state = State::Code; continue; }
                break;
        }
        if (state != State::Code) code[i] = 0;
        if (i < text.size() && c == '\n') lineStart = true;
        else if (!std::isspace(static_cast<unsigned char>(c))) lineStart = false;
    }
    return code;
}

bool IsIdentifierChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// Scans an expression operand forward from `begin` and returns where it ends (exclusive), or npos
// when the text is not a well-formed operand. Brackets nest; a '<' written directly after an
// identifier (SPIRV-Cross spaces its binary operators) opens a template argument list, so commas
// and ':' inside "vec<float, 2>" do not end the operand. Stops at the first ':' (not "::") that
// is not claimed by a nested '?'. For the middle operand (`middle`), a ';' or an unmatched closing
// bracket before that ':' means it is not a ternary (npos). For the last operand, the end is also a
// top-level ',' or ';', an unmatched closing bracket, or the end of the text.
std::size_t ScanOperand(const std::string& s, const std::vector<char>& code, std::size_t begin, bool middle) {
    std::vector<int> angles(1, 0);  // template depth per bracket depth
    int nested = 0;
    for (std::size_t i = begin; i < s.size(); ++i) {
        if (!code[i]) continue;
        const char c = s[i];
        const char prev = i > 0 ? s[i - 1] : '\0';
        const char next = i + 1 < s.size() ? s[i + 1] : '\0';
        const bool top = angles.size() == 1 && angles.back() == 0;
        if (c == '(' || c == '[' || c == '{') {
            angles.push_back(0);
        } else if (c == ')' || c == ']' || c == '}') {
            if (angles.size() == 1) return middle ? std::string::npos : i;
            angles.pop_back();
        } else if (c == '<') {
            if (IsIdentifierChar(prev) && next != '<' && next != '=') ++angles.back();
        } else if (c == '>') {
            if (angles.back() > 0 && prev != '-' && next != '=') --angles.back();
        } else if (c == '?') {
            ++nested;
        } else if (c == ':') {
            if (next == ':') { ++i; continue; }
            if (prev == ':') continue;
            if (nested > 0) { --nested; continue; }
            if (top) return i;
        } else if (c == ';') {
            if (angles.size() == 1) return middle ? std::string::npos : i;
        } else if (c == ',') {
            if (!middle && top) return i;
        }
    }
    return middle ? std::string::npos : s.size();
}

}  // namespace

std::string WrapTernaryOperands(const std::string& msl) {
    std::string s = msl;
    std::vector<char> code = CodeMask(s);
    std::vector<std::size_t> questions;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (code[i] && s[i] == '?') questions.push_back(i);
    }
    static const std::string open = "(__anyps5_prv{}, ";
    // Right to left: a ternary nested in a later operand is wrapped first, and insertions never
    // move a '?' that is still to be processed.
    for (auto it = questions.rbegin(); it != questions.rend(); ++it) {
        const std::size_t q = *it;
        const std::size_t colon = ScanOperand(s, code, q + 1, true);
        if (colon == std::string::npos) continue;
        const std::size_t end = ScanOperand(s, code, colon + 1, false);
        if (end == std::string::npos) continue;
        auto trim = [&](std::size_t& b, std::size_t& e) {
            while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
            while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
        };
        std::size_t mb = q + 1, me = colon, fb = colon + 1, fe = end;
        trim(mb, me);
        trim(fb, fe);
        if (mb == me || fb == fe) continue;  // "a ?: b" or malformed: leave it to clang
        auto insert = [&](std::size_t at, const std::string& text) {
            s.insert(at, text);
            code.insert(code.begin() + static_cast<std::ptrdiff_t>(at), text.size(), 1);
        };
        insert(fe, ")");
        insert(fb, open);
        insert(me, ")");
        insert(mb, open);
    }
    return s;
}

std::string PrepareMslForClang(const std::string& msl) {
    static const std::regex entry(R"(\[\[(mesh|object)\]\]\s+void\s)");
    static const std::regex functionConstant(R"(^(\s*constant\s+[^;=]*\[\[function_constant\(\d+\)\]\])\s*;)");
    static const std::regex programConstant(R"(^constant\s+(?=(bool|char|uchar|short|ushort|int|uint|long|ulong|half|float|size_t)\s+\w+\s*(\[\[|=|;)))");
    static const std::regex addressSpace(R"(\b(thread|device|constant|threadgroup|threadgroup_imageblock|ray_data|object_data)\b)");
    static const std::regex aliasCast(R"((reinterpret_cast<.*[^\w])constant \(&\))");
    // A declaration header: "... name(params) qualifiers" or "... operator[] (params) qualifiers",
    // optionally "= default;", with no statement keyword in front. The look-ahead takes the leading
    // whitespace itself: after "^\s*" it could be satisfied by backtracking into the indentation.
    static const std::regex memberHeader(R"(^(?!\s*(if|for|while|switch|return|else|do|case)\b)\s*[^;{}]*\([^;{}]*\)[^;{}()]*(=\s*default\s*;)?\s*$)");
    std::vector<std::string> lines;
    {
        std::istringstream in(msl);
        std::string line;
        while (std::getline(in, line)) lines.push_back(line);
    }
    // A template head or a function-attribute line ("static inline __attribute__((always_inline))")
    // written on its own line belongs to the declaration that follows it.
    static const std::regex declarationPrefix(R"(^\s*(template\s*<.*>|static\s+inline\s+__attribute__\(\(always_inline\)\)|inline)\s*$)");
    std::vector<std::vector<std::string>> frames(1);
    std::vector<std::string> out;
    out.reserve(lines.size());
    for (std::size_t i = 0; i < lines.size(); ++i) {
        std::string line = lines[i];
        // Overloads that differ only in address spaces the shim maps together (spvUnsafeArray,
        // spvStorageMatrix, spvGatherConstOffsets, ...) would be redeclarations: blank every later
        // one, with its body and the template head / attribute lines in front of it.
        if (std::regex_search(line, addressSpace) && std::regex_match(line, memberHeader)) {
            std::size_t prefixBegin = out.size();
            while (prefixBegin > 0 && std::regex_match(out[prefixBegin - 1], declarationPrefix)) --prefixBegin;
            std::string key;
            for (std::size_t p = prefixBegin; p < out.size(); ++p) key += NormalizeAddressSpaces(out[p]) + '\n';
            key += NormalizeAddressSpaces(line);
            auto& seen = frames.back();
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
                for (std::size_t p = prefixBegin; p < out.size(); ++p) out[p].clear();
                out.emplace_back();
                const bool singleLine = line.find(';') != std::string::npos;
                if (!singleLine) {
                    int depth = 0;
                    bool opened = false;
                    while (i + 1 < lines.size()) {
                        ++i;
                        depth += BraceDelta(lines[i]);
                        opened = opened || lines[i].find('{') != std::string::npos;
                        out.emplace_back();
                        if (opened && depth <= 0) break;
                    }
                }
                continue;
            }
            seen.push_back(key);
        }
        line = std::regex_replace(line, entry, "__kernel void ");
        line = std::regex_replace(line, functionConstant, "$1 = {};");
        // Program-scope scalar constant variables are constant expressions in MSL (array sizes,
        // template arguments). The shim maps constant to __global, so make them const explicitly.
        // Only scalars: aggregates are passed to SPIRV-Cross helpers taking non-const constant refs.
        if (frames.size() == 1) line = std::regex_replace(line, programConstant, "const constant ");
        // SPIRV-Cross overlays an Aliased descriptor on the earlier member of the argument buffer:
        // reinterpret_cast<volatile device T* constant (&)[N]>(spvDescriptorSet0.buffers). In MSL the
        // constant address space is read-only, so adding volatile below a const level is a legal
        // qualification change; the shim's constant is __global (not const) and clang reports
        // "casts away qualifiers". Spell the implied const out for the check.
        line = std::regex_replace(line, aliasCast, "$1const constant (&)");
        for (const char c : line) {
            if (c == '{') frames.emplace_back();
            else if (c == '}' && frames.size() > 1) frames.pop_back();
        }
        out.push_back(std::move(line));
    }
    std::string text;
    for (const auto& line : out) {
        text += line;
        text += '\n';
    }
    return WrapTernaryOperands(text);
}

SyntaxCheckResult CheckMslSyntax(const std::string& mslPath, const SyntaxCheckOptions& options) {
    SyntaxCheckResult result;
    std::string source;
    {
        std::ifstream file(mslPath, std::ios::binary);
        if (!file) {
            result.output = "cannot read " + mslPath;
            return result;
        }
        source.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    const std::string checkPath = mslPath + ".syntax-check.cpp";
    {
        std::ofstream file(checkPath, std::ios::binary);
        file << PrepareMslForClang(source);
        if (!file) {
            result.output = "cannot write " + checkPath;
            return result;
        }
    }
    const std::string include = "-I" + options.shimDirectory;
    const std::string prelude = options.shimDirectory + "/anyps5_msl_prelude.h";
    // C++ for OpenCL 1.0 gives MSL's address spaces real meaning (device and constant=__global,
    // threadgroup=__local, thread=__private); see shim/gen_shim.py.
    std::vector<std::string> args = {
        options.clang, "-fsyntax-only", "-x", "clcpp", "-cl-std=clc++1.0", "-cl-no-stdinc",
        "-Xclang", "-cl-ext=+cl_khr_fp16", "-fdeclspec", "-ferror-limit=50", include, "-include", prelude,
        "-Wno-unknown-attributes", "-Wno-unused-value", "-Wno-ignored-attributes", "-Wno-unused-variable",
        "-Wno-missing-prototypes", "-Wno-ignored-pragmas", "-Wno-unknown-pragmas", "-Werror=return-type", checkPath,
    };
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    int pipeFds[2];
    if (pipe(pipeFds) != 0) {
        result.output = std::string("pipe: ") + std::strerror(errno);
        return result;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, pipeFds[0]);
    posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipeFds[1]);
    pid_t pid = 0;
    const int spawned = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pipeFds[1]);
    if (spawned != 0) {
        close(pipeFds[0]);
        result.output = "cannot start " + options.clang + ": " + std::strerror(spawned);
        return result;
    }
    std::array<char, 4096> buffer{};
    ssize_t got = 0;
    while ((got = read(pipeFds[0], buffer.data(), buffer.size())) > 0) result.output.append(buffer.data(), static_cast<std::size_t>(got));
    close(pipeFds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    result.ran = true;
    result.ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (result.ok) std::remove(checkPath.c_str());  // kept on failure so the diagnostics can be read
    return result;
}

}
