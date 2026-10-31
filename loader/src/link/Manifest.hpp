// PRX export manifest: what the native PRX port (runtime/prx) implements, by NID.
//
// Produced by tools/prx_manifest.py (libclang scan of the *built* prx sources, runtime/prx/tools/sources.sh),
// consumed by ps5link (build-time import resolution, build report) and ldr-import-report.
//
// Format (UTF-8 text, tab separated, '#' comments):
//   # ldr-prx-manifest 1
//   <nid> \t <library> \t <name> \t <kind> \t <status> \t <bridge> \t <signature>
//   # ldr-prx-manifest 2   (same, plus)  \t <abi> \t <link>
// abi:    'ret:arg,arg' exact host scalar types (v b i8 u8 i16 u16 i32 u32 i64 u64 p f32 f64), '' when not all scalar,
//         'data' for data exports
// link:   the definition's symbol as another TU reaches it (mangled name, or "<nid>_nid_no_patch_cut" for an
//         APS5_EXPORT alias); '' for internal linkage. Consumed by launcher/tools/gen_host_exports.py.
// kind:   func | data
// status: implemented | partial (reaches NotImplemented on some path) | abort (always aborts loudly)
// bridge: scalar (the loader's type-deduced thunk handles it) | needs-R4:<reason> (struct by value,
//         variadic, long double, C++ class type...: bound only once the R-4 thunk generator exists)
#pragma once
#include <map>
#include <string>
#include <vector>

namespace ldr {

struct ManifestEntry {
    std::string nid, library, name, kind, status, bridge, signature;
    std::string abi, link;  // format 2 only (empty for format 1)
    bool bridgeable() const { return bridge == "scalar"; }
};

class Manifest {
public:
    static Manifest load(const std::string& path);  // throws on malformed lines / duplicate (library, nid)
    bool empty() const { return byNid_.empty(); }
    // all entries with this NID (several libraries may export the same NID)
    std::vector<const ManifestEntry*> find(const std::string& nid) const;
    // preferred provider for an import from `library`: exact library match first, else the only entry
    const ManifestEntry* resolve(const std::string& nid, const std::string& library, std::string* ambiguity) const;
    size_t size() const { return entries_.size(); }
    const std::vector<ManifestEntry>& entries() const { return entries_; }

private:
    std::vector<ManifestEntry> entries_;
    std::multimap<std::string, size_t> byNid_;
};

// NID -> human name database (optional): lines "<nid> <name>" (runtime/prx/tools/nid.py output format)
std::map<std::string, std::string> loadNidNames(const std::string& path);

}  // namespace ldr
