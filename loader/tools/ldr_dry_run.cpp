// ldr-dry-run — inspect loader bindings without starting guest code.
//
// This is the launcher-facing preflight path: the loader remains the sole authority for
// dependency traversal, import binding, TLS validation, and relocation validation. The
// observer data is copied before a failed dlopen can release a descriptor, then emitted
// in a stable order without runtime addresses (which are intentionally nondeterministic).
#include "ldr/loader.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <tuple>
#include <vector>

namespace {

struct Binding {
    std::string module;
    uint32_t importIndex = 0;
    std::string nid;
    std::string library;
    std::string importModule;
    std::string name;
    uint32_t symType = 0;
    uint32_t kind = 0;
    std::string provider;
};

struct Report {
    std::string input;
    int result = LDR_OK;
    std::string error;
    std::vector<Binding> bindings;
};

const char* kindName(uint32_t kind) {
    switch (kind) {
        case LDR_BIND_GUEST: return "guest";
        case LDR_BIND_LIBC_FALLBACK: return "libc-fallback";
        case LDR_BIND_HOST: return "host";
        case LDR_BIND_HOST_DATA: return "host-data";
        case LDR_BIND_WEAK_ZERO: return "weak-zero";
        case LDR_BIND_MISSING_THUNK: return "missing-thunk";
        case LDR_BIND_MISSING: return "missing";
        default: return "unknown";
    }
}

std::string jsonString(const std::string& value) {
    std::string out = "\"";
    static constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out += hex[c >> 4];
                    out += hex[c & 0xf];
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out + '"';
}

void onBinding(const ldr_bind_event* event, void* opaque) {
    auto* report = static_cast<Report*>(opaque);
    if (!event || !event->module || event->import_index >= event->module->import_count) return;
    const ldr_import& import = event->module->imports[event->import_index];
    Binding binding;
    binding.module = event->module->file_name ? event->module->file_name : "?";
    binding.importIndex = event->import_index;
    binding.nid = import.nid ? import.nid : "";
    binding.library = import.library ? import.library : "";
    binding.importModule = import.module ? import.module : "";
    binding.name = import.name ? import.name : "";
    binding.symType = import.sym_type;
    binding.kind = event->kind;
    binding.provider = event->provider ? event->provider : "";
    report->bindings.push_back(std::move(binding));
}

void sortBindings(std::vector<Binding>& bindings) {
    std::sort(bindings.begin(), bindings.end(), [](const Binding& a, const Binding& b) {
        return std::tie(a.module, a.importIndex, a.library, a.nid, a.kind, a.provider) <
               std::tie(b.module, b.importIndex, b.library, b.nid, b.kind, b.provider);
    });
}

void printText(const Report& report) {
    std::cout << "input: " << report.input << '\n';
    std::cout << "status: " << (report.result == LDR_OK ? "ok" : "failed") << '\n';
    if (!report.error.empty()) std::cout << "error: " << report.error << '\n';
    std::cout << "bindings: " << report.bindings.size() << '\n';
    for (const Binding& b : report.bindings) {
        std::cout << "bind: module=" << b.module << " import=" << b.importIndex << " library=" << b.library << " nid=" << b.nid
                  << " import-module=" << b.importModule << " type=" << b.symType << " kind=" << kindName(b.kind)
                  << " provider=" << (b.provider.empty() ? "-" : b.provider);
        if (!b.name.empty()) std::cout << " name=" << b.name;
        std::cout << '\n';
    }
}

void printJson(const Report& report) {
    std::cout << "{\"input\":" << jsonString(report.input) << ",\"status\":"
              << jsonString(report.result == LDR_OK ? "ok" : "failed");
    if (!report.error.empty()) std::cout << ",\"error\":" << jsonString(report.error);
    std::cout << ",\"bindings\":[";
    for (size_t i = 0; i < report.bindings.size(); ++i) {
        const Binding& b = report.bindings[i];
        if (i) std::cout << ',';
        std::cout << "{\"module\":" << jsonString(b.module) << ",\"import\":" << b.importIndex
                  << ",\"library\":" << jsonString(b.library) << ",\"nid\":" << jsonString(b.nid)
                  << ",\"import_module\":" << jsonString(b.importModule) << ",\"type\":" << b.symType
                  << ",\"kind\":" << jsonString(kindName(b.kind)) << ",\"provider\":" << jsonString(b.provider);
        if (!b.name.empty()) std::cout << ",\"name\":" << jsonString(b.name);
        std::cout << '}';
    }
    std::cout << "]}\n";
}

void usage() {
    std::cerr << "usage: ldr-dry-run --module-dir DIR --input FILE [--format text|json]\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string moduleDir;
    std::string input;
    std::string format = "text";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](const char* option) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "ldr-dry-run: missing value for " << option << '\n';
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--module-dir") moduleDir = next("--module-dir");
        else if (arg == "--input" || arg == "--module") input = next(arg.c_str());
        else if (arg == "--format") format = next("--format");
        else if (arg == "--help" || arg == "-h") {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }
    if (moduleDir.empty() || input.empty() || (format != "text" && format != "json")) {
        usage();
        return 2;
    }

    Report report;
    report.input = input;
    ldr_config config{};
    int rc = ldr_init(&config);
    if (rc == LDR_OK) rc = ldr_set_module_directory(moduleDir.c_str());
    if (rc == LDR_OK) {
        ldr_set_missing_import_policy(LDR_MISSING_FAIL);
        ldr_set_bind_observer(onBinding, &report);
        // Deliberately do not call ldr_start_module/ldr_start_all/ldr_run_entry: this is a
        // static preflight and must never execute guest entry points or initialisers.
        rc = ldr_load_with_dependencies(input.c_str());
        ldr_set_bind_observer(nullptr, nullptr);
    }
    // Load calls return a positive module handle on success; only negative values are errors.
    const bool ok = rc >= LDR_OK;
    report.result = ok ? LDR_OK : rc;
    if (!ok) report.error = ldr_last_error();
    sortBindings(report.bindings);

    if (format == "json") printJson(report);
    else printText(report);
    if (!ok) std::cerr << "ldr-dry-run: error: " << report.error << '\n';
    if (rc == LDR_EUNRESOLVED) return 3;
    return ok ? 0 : 4;
}
