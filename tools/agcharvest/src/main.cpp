// anyps5-agc-harvest: offline AGC (PS5) shader -> SPIR-V for the Metal backend, from a UE shader archive's
// stored entries. Never executes guest code: it parses headers, decodes RDNA2 and runs AnyPS5's recompiler.
//
//   anyps5-agc-harvest -o OUTDIR --summary FILE.jsonl LIST
// LIST: one entry per line, "<stored entry file> <uncompressed size> <name>" (LZ4-block compressed, as stored
// in ShaderArchive-*.ushaderbytecode v2), or "<payload file> 0 <name>" for an already decompressed payload.
// Writes OUTDIR/<name>.spv for every shader the recompiler accepts and one JSON line per entry.
// SPDX-License-Identifier: GPL-2.0-only
#include "AgcPayload.hpp"
#include "Harvest.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace agcharvest;

namespace {

std::string Quote(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
            else out += c;
        }
    }
    return out + "\"";
}

std::vector<std::byte> ReadFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw PayloadError("io", "cannot read " + path);
    std::vector<char> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) out[i] = static_cast<std::byte>(raw[i]);
    return out;
}

}

int main(int argc, char** argv) {
    std::string outDir, summaryPath, listPath;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if ((a == "-o" || a == "--out-dir") && i + 1 < argc) outDir = argv[++i];
        else if (a == "--summary" && i + 1 < argc) summaryPath = argv[++i];
        else listPath = a;
    }
    if (outDir.empty() || summaryPath.empty() || listPath.empty()) {
        std::fprintf(stderr, "usage: anyps5-agc-harvest -o OUTDIR --summary FILE.jsonl LIST\n");
        return 2;
    }
    fs::create_directories(outDir);
    std::ifstream list(listPath);
    std::ofstream summary(summaryPath, std::ios::app);
    std::string line;
    int total = 0, ok = 0;
    while (std::getline(list, line)) {
        std::istringstream fields(line);
        std::string file, name;
        std::size_t usize = 0;
        if (!(fields >> file >> usize >> name)) continue;
        ++total;
        HarvestResult r;
        int type = -1;
        try {
            auto bytes = ReadFile(file);
            if (usize != 0) bytes = Lz4BlockDecompress(bytes, usize);
            const auto shader = ParsePayload(bytes);
            type = shader.type;
            r = Harvest(shader);
        } catch (const PayloadError& e) {
            r.phase = "payload"; r.code = e.code; r.message = e.what();
        } catch (const std::exception& e) {
            r.phase = "payload"; r.code = "other"; r.message = e.what();
        }
        if (r.ok) {
            std::ofstream spv(fs::path(outDir) / (name + ".spv"), std::ios::binary);
            spv.write(reinterpret_cast<const char*>(r.spirv.data()), static_cast<std::streamsize>(r.spirv.size() * 4));
            ++ok;
        }
        char key[32];
        std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(r.variantKey));
        summary << "{\"name\":" << Quote(name) << ",\"type\":" << type << ",\"stage\":" << Quote(r.stage) << ",\"ok\":" << (r.ok ? "true" : "false")
                << ",\"phase\":" << Quote(r.phase) << ",\"code\":" << Quote(r.code) << ",\"key\":\"" << key << "\",\"message\":" << Quote(r.message.substr(0, 600)) << "}\n";
        summary.flush();
    }
    std::printf("%d entries, %d translated to SPIR-V\n", total, ok);
    return 0;
}
