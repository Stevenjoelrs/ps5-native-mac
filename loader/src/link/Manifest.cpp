#include "Manifest.hpp"

#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace ldr {

static std::vector<std::string> splitTabs(const std::string& s) {
    std::vector<std::string> out;
    size_t b = 0;
    for (;;) {
        size_t e = s.find('\t', b);
        out.push_back(s.substr(b, e == std::string::npos ? std::string::npos : e - b));
        if (e == std::string::npos) break;
        b = e + 1;
    }
    return out;
}

Manifest Manifest::load(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open PRX manifest " + path);
    Manifest m;
    std::string line;
    int n = 0;
    int version = 0;  // from the header line: 1 = 7 fields, 2 = 9 fields (+ abi, link)
    std::set<std::pair<std::string, std::string>> seen;
    while (std::getline(in, line)) {
        ++n;
        if (line.empty()) continue;
        if (line[0] == '#') {
            if (!version && line.rfind("# ldr-prx-manifest 1", 0) == 0) version = 1;
            else if (!version && line.rfind("# ldr-prx-manifest 2", 0) == 0) version = 2;
            continue;
        }
        if (!version) throw std::runtime_error(path + ": missing '# ldr-prx-manifest 1|2' header before line " + std::to_string(n));
        auto f = splitTabs(line);
        const size_t want = version == 1 ? 7 : 9;  // format 2 adds abi + link (launcher host-export table)
        if (f.size() != want)
            throw std::runtime_error(path + ":" + std::to_string(n) + ": expected " + std::to_string(want) + " tab-separated fields (format " +
                                     std::to_string(version) + ")");
        ManifestEntry e{f[0], f[1], f[2], f[3], f[4], f[5], f[6], version == 2 ? f[7] : "", version == 2 ? f[8] : ""};
        if (e.nid.size() != 11) throw std::runtime_error(path + ":" + std::to_string(n) + ": bad NID '" + e.nid + "'");
        if (e.kind != "func" && e.kind != "data") throw std::runtime_error(path + ":" + std::to_string(n) + ": bad kind '" + e.kind + "'");
        if (e.status != "implemented" && e.status != "partial" && e.status != "abort")
            throw std::runtime_error(path + ":" + std::to_string(n) + ": bad status '" + e.status + "'");
        if (e.bridge != "scalar" && e.bridge.rfind("needs-R4:", 0) != 0)
            throw std::runtime_error(path + ":" + std::to_string(n) + ": bad bridge class '" + e.bridge + "'");
        if (!seen.insert({e.library, e.nid}).second)
            throw std::runtime_error(path + ":" + std::to_string(n) + ": duplicate export " + e.library + "/" + e.nid + " (" + e.name + ")");
        m.byNid_.emplace(e.nid, m.entries_.size());
        m.entries_.push_back(std::move(e));
    }
    if (!version) throw std::runtime_error(path + ": not an ldr PRX manifest");
    return m;
}

std::vector<const ManifestEntry*> Manifest::find(const std::string& nid) const {
    std::vector<const ManifestEntry*> v;
    auto [a, b] = byNid_.equal_range(nid);
    for (auto it = a; it != b; ++it) v.push_back(&entries_[it->second]);
    return v;
}

const ManifestEntry* Manifest::resolve(const std::string& nid, const std::string& library, std::string* ambiguity) const {
    auto c = find(nid);
    if (c.empty()) return nullptr;
    for (auto* e : c)
        if (e->library == library) return e;
    if (c.size() == 1) return c[0];
    if (ambiguity) {
        std::ostringstream o;
        o << "NID " << nid << " is exported by " << c.size() << " libraries (";
        for (size_t i = 0; i < c.size(); ++i) o << (i ? ", " : "") << c[i]->library;
        o << ") and none is the importing library '" << library << "'";
        *ambiguity = o.str();
    }
    return nullptr;
}

std::map<std::string, std::string> loadNidNames(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open NID name list " + path);
    std::map<std::string, std::string> m;
    std::string nid, name;
    while (in >> nid >> name) m.emplace(nid, name);
    return m;
}

}  // namespace ldr
