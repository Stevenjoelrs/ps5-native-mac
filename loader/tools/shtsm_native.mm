// shtsm-native — the native title launcher (PX-LAUNCH).
//
// The launcher owns the process-level order that cannot be inferred by a
// recompiled module: initialise the loader, register the generated PRX host
// exports, set the guest argv, load dependency-ordered descriptors, enter the
// guest thread/TLS, start PRX initialisers, and finally call the executable
// entry point.  On macOS AppKit must stay on the process main thread, so the
// title runs on a worker while [NSApplication run] services Cocoa and the
// CAMetalLayer.

#if !defined(__APPLE__)
#error "shtsm-native is a macOS launcher"
#endif

#import <AppKit/AppKit.h>

#include <dispatch/dispatch.h>

#include <cxxabi.h>
#include <objc/runtime.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "ldr/loader.h"
#include "ldr/prx_bridge.hpp"
#include "platform/thread.hpp"
#include "prx/libSceVideoOut/include/CocoaDisplayHost.hpp"
#include "prx/common/include/rt/mounts.hpp"
#include "shtsm_rhi_trace.hpp"

extern "C" const ldr_host_export* shtsm_generated_exports(std::size_t* count);

// Process.cpp deliberately keeps this launcher-only entry point out of the
// public PRX headers.  It stores the title argv used by getargc/getargv; the
// declaration is kept here so the launcher cannot accidentally use the host's
// own argv after the title has started.
extern "C" void ProcessSetArguments_nid_no_patch(int count, const char* const* values);

#ifdef SHTSM_SOS_STUBS
namespace shtsm {
int SosStubsRegister();
void SosAfterLoad(int executable);
}
#endif

namespace {

struct Options {
    std::string module_dir;
    std::string input = "eboot.bin";
    std::string runtime_config;  // guest mounts (app0/savedata/temp[/download0]); required for a title run
    bool preflight = false;
    bool verbose = false;
    bool diagnostic_missing = false;
    std::vector<std::string> guest_args;
};

void Usage() {
    std::cerr << "usage: shtsm-native --module-dir DIR [--input eboot.bin] [--preflight] [--verbose] [--diagnostic-missing] [--runtime-config FILE] [-- TITLE_ARGS...]\n";
}

bool Parse(int argc, char** argv, Options* out) {
    bool guest_tail = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] != nullptr ? argv[i] : "";
        if (guest_tail) {
            out->guest_args.push_back(arg);
        } else if (arg == "--") {
            guest_tail = true;
        } else if (arg == "--module-dir") {
            if (++i >= argc) return false;
            out->module_dir = argv[i];
        } else if (arg == "--input") {
            if (++i >= argc) return false;
            out->input = argv[i];
        } else if (arg == "--runtime-config") {
            if (++i >= argc) return false;
            out->runtime_config = argv[i];
        } else if (arg == "--preflight") {
            out->preflight = true;
        } else if (arg == "--verbose") {
            out->verbose = true;
        } else if (arg == "--diagnostic-missing") {
            out->diagnostic_missing = true;
        } else if (arg == "--help" || arg == "-h") {
            Usage();
            std::exit(0);
        } else {
            return false;
        }
    }
    if (out->module_dir.empty()) return false;
    if (out->guest_args.empty()) out->guest_args.push_back(out->input);
    return true;
}

int Fail(const char* step, int rc) {
    std::cerr << "shtsm-native: " << step << " failed (" << rc << "): " << ldr_last_error() << '\n';
    return 1;
}

int RunTitle(const Options& options) {
    // Ported PRX services may call back into recompiled guest functions during
    // module initialisation. Install the loader bridge before loading or
    // starting any descriptor so those crossings use the calling guest state.
    rt::guest::SetBridge(ldr::PrxBridge());
    // The guest filesystem namespace exists only through these mounts (rt/mounts.hpp); a title run without
    // them fails on its first /temp0 or /app0 access, so a missing config is a launcher error, loudly.
    if (!options.preflight) {
        if (options.runtime_config.empty()) {
            std::cerr << "shtsm-native: --runtime-config FILE is required (keys: app0, savedata, temp)\n";
            return 1;
        }
        try {
            rt::mounts::Apply(rt::mounts::LoadFile(options.runtime_config));
        } catch (const std::exception& error) {
            std::cerr << "shtsm-native: runtime config: " << error.what() << '\n';
            return 1;
        }
        if (options.verbose) {
            const auto& m = rt::mounts::Current();
            std::cerr << "shtsm-native: mounts app0=" << m.app0 << " savedata=" << m.savedata << " temp=" << m.temp << '\n';
        }
    }
    ldr_config config{};
    config.verbose = options.verbose ? 1u : 0u;
    config.allow_missing_data = options.diagnostic_missing ? 1u : 0u;
    int rc = ldr_init(&config);
    if (rc != LDR_OK) return Fail("ldr_init", rc);

    std::size_t export_count = 0;
    const ldr_host_export* exports = shtsm_generated_exports(&export_count);
    if (exports == nullptr || export_count == 0) {
        std::cerr << "shtsm-native: generated host-export table is empty\n";
        return 1;
    }
    rc = ldr_register_host_exports(exports, export_count);
    if (rc != LDR_OK) return Fail("ldr_register_host_exports", rc);
#ifdef SHTSM_SOS_STUBS
    // SoS tier-A launcher stubs (tools/sos_stubs.cpp, -DLDR_SOS_STUBS=ON): imports runtime/prx lacks.
    rc = shtsm::SosStubsRegister();
    if (rc < 0) return Fail("SosStubsRegister", rc);
#endif
    rc = ldr_set_module_directory(options.module_dir.c_str());
    if (rc != LDR_OK) return Fail("ldr_set_module_directory", rc);

    // A first boot must never silently turn an unimplemented import into a
    // callable stub.  --preflight is therefore a strict gate too.
    ldr_set_missing_import_policy(options.diagnostic_missing ? LDR_MISSING_THUNK : LDR_MISSING_FAIL);
    if (options.diagnostic_missing)
        std::cerr << "shtsm-native: diagnostic missing-import thunks enabled; unresolved calls remain fatal\n";

    std::vector<const char*> argv;
    argv.reserve(options.guest_args.size());
    for (const std::string& value : options.guest_args) argv.push_back(value.c_str());
    ProcessSetArguments_nid_no_patch(static_cast<int>(argv.size()), argv.data());

    const int executable = ldr_load_with_dependencies(options.input.c_str());
    if (executable < 0) return Fail("ldr_load_with_dependencies", executable);
    // RHI-P0 trace-only hooks (APS5_RHI_TRACE=1; unset installs nothing). Before any guest code runs; under
    // --preflight this verifies every hook against the loaded image without running guest code.
    shtsm::RhiTraceInstall(executable);
#ifdef SHTSM_SOS_STUBS
    shtsm::SosAfterLoad(executable);
#endif
    if (options.preflight) {
        std::cerr << "shtsm-native: preflight loaded " << options.input << " (handle " << executable << ")\n";
        return 0;
    }

    if (ldr_thread_enter(nullptr, 16u * 1024u * 1024u) == nullptr) {
        std::cerr << "shtsm-native: ldr_thread_enter failed\n";
        return 1;
    }
    rc = ldr_start_all();
    if (rc != LDR_OK) return Fail("ldr_start_all", rc);

    std::cerr << "shtsm-native: entering " << options.input << " (handle " << executable << ")\n";
    // ldr_run_entry is intentionally noreturn: returning from the PS5 entry
    // point is a loader fatal, matching the console's process contract.
    ldr_run_entry(executable, static_cast<int>(argv.size()), argv.data(), 0);
    return 1;
}

}  // namespace

// Names the exception being handled by a catch (...) in the guest bridge (ldr/bridge.hpp): an Objective-C
// NSException (Metal API validation) with its name and reason, else the C++ type.
extern "C" const char* ldr_describe_current_exception() {
    static thread_local char buf[1024];
    @try {
        throw;
    } @catch (NSException* e) {
        snprintf(buf, sizeof buf, "Objective-C exception %s: %s", e.name.UTF8String ?: "?", e.reason.UTF8String ?: "?");
    } @catch (id e) {
        snprintf(buf, sizeof buf, "Objective-C exception object of class %s", object_getClassName(e));
    } @catch (...) {
        const std::type_info* t = __cxxabiv1::__cxa_current_exception_type();
        snprintf(buf, sizeof buf, "a C++ exception of type %s", t ? t->name() : "?");
    }
    return buf;
}

int main(int argc, char** argv) {
    Options options;
    if (!Parse(argc, argv, &options)) {
        Usage();
        return 2;
    }

    // Keep the descriptor/import path testable on a headless CI invocation.
    // The real title path below is the only path that creates Cocoa objects.
    if (options.preflight) return RunTitle(options);

    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        [app finishLaunching];
        auto host = rt::display::CreateCocoaHost();
        rt::display::SetHost(host);

        std::atomic<int> result{-1};
        std::thread title([&] {
            // PX-THREAD-QOS: the guest's main/render thread is the one the frame clock waits on.
            rt::platform::SetCurrentThreadQos(rt::platform::ThreadQos::UserInteractive);
            int status = 1;
            try {
                status = RunTitle(options);
            } catch (const std::exception& error) {
                std::cerr << "shtsm-native: title thread exception: " << error.what() << '\n';
            } catch (...) {
                std::cerr << "shtsm-native: title thread raised an unknown exception\n";
            }
            result.store(status, std::memory_order_release);
            // Wake the main thread out of [NSApplication run] after an error
            // or a returning test title.  A normal title calls its guest exit
            // path, which terminates AppKit itself.
            dispatch_async(dispatch_get_main_queue(), ^{
                if ([NSApp isRunning]) [NSApp terminate:nil];
            });
        });
        [app activateIgnoringOtherApps:YES];
        [app run];
        title.join();
        host->Destroy();
        return result.load(std::memory_order_acquire);
    }
}
