/* (1.14.27) Validation records: see include/common/validity.h and docs/validity.md. */
#include "common/validity.h"
#include "params/part_records.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

namespace pimid {
namespace validity {
namespace {

struct Range {
    std::string key;
    std::vector<std::string> values;   // one of these words (case ignored), or
    bool hasMin = false, hasMax = false;
    double min = 0.0, max = 0.0;       // a number in [min, max]
    bool absentInside = true;          // a key the configuration does not set: the preset's or the default value, inside unless told
};
struct Check {
    std::string test, sha, source, quantity, result, value, release;
    double tol = 0.0;
    std::vector<Range> range;
};
struct Part { std::string name; std::vector<Check> checks; };
struct Record { std::string file; std::vector<Part> parts; };

std::vector<std::pair<std::string, std::string>> g_used;   // (kind, preset), in the order the run first read them
std::set<std::string> g_usedIds;
std::map<std::string, Record> g_rec;                       // "kind/preset" -> its record
YAML::Node g_cfg;
bool g_set = false, g_on = true, g_done = false;

[[noreturn]] void fatal(const std::string& file, const std::string& what) {
    std::cerr << "[validity] FATAL: " << file << ": " << what << "." << std::endl;
    std::exit(2);
}
std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string word(const YAML::Node& n, const std::string& file, const std::string& what) {
    if (!n.IsDefined() || n.IsNull()) fatal(file, what + " is missing");
    if (!n.IsScalar()) fatal(file, what + " must be one word or number");
    return n.Scalar();
}
bool toNumber(const std::string& s, double& v) {
    char* e = nullptr;
    v = std::strtod(s.c_str(), &e);
    return e != s.c_str() && *e == '\0';
}
double number(const YAML::Node& n, const std::string& file, const std::string& what) {
    const std::string s = word(n, file, what);
    double v = 0.0;
    if (!toNumber(s, v)) fatal(file, what + " must be a number, not '" + s + "'");
    return v;
}
void onlyFields(const YAML::Node& n, const std::set<std::string>& ok, const std::string& file, const std::string& where) {
    if (!n.IsMap()) fatal(file, where + " must be a map");
    for (const auto& kv : n) {
        const std::string k = kv.first.IsScalar() ? kv.first.Scalar() : std::string("(not a word)");
        if (!ok.count(k)) fatal(file, where + ": unknown field '" + k + "'");
    }
}

Record load(const std::string& file, const std::string& kind, const std::string& preset, const std::function<bool(const std::string&)>& known) {
    YAML::Node n;
    try { n = YAML::LoadFile(file); } catch (const std::exception& e) { fatal(file, std::string("does not parse: ") + e.what()); }
    onlyFields(n, {"validity", "subject", "parts"}, file, "the record");
    if (word(n["validity"], file, "validity") != "1") fatal(file, "the schema version (validity) must be 1");
    onlyFields(n["subject"], {"kind", "preset"}, file, "subject");
    if (word(n["subject"]["kind"], file, "subject.kind") != kind || word(n["subject"]["preset"], file, "subject.preset") != preset)
        fatal(file, "subject must name the record's own place: kind " + kind + ", preset " + preset);
    Record r;
    r.file = file;
    if (!n["parts"].IsSequence() || n["parts"].size() == 0) fatal(file, "parts must be a list of at least one part");
    for (const auto& p : n["parts"]) {
        onlyFields(p, {"part", "checks"}, file, "a part");
        Part P;
        P.name = word(p["part"], file, "part");
        const std::string w = "part " + P.name;
        if (!p["checks"].IsSequence() || p["checks"].size() == 0) fatal(file, w + ": checks must be a list of at least one check");
        for (const auto& c : p["checks"]) {
            onlyFields(c, {"test", "sha256", "against", "measured", "quantity", "range", "tolerance_pct", "result", "value", "release", "note"}, file, w + ", a check");
            Check C;
            C.test = word(c["test"], file, w + ": test");
            const std::string wc = w + ", " + C.test;
            C.sha = word(c["sha256"], file, wc + ": sha256");
            if (C.sha.size() != 64 || C.sha.find_first_not_of("0123456789abcdef") != std::string::npos)
                fatal(file, wc + ": sha256 must be 64 lower-case hexadecimal digits");
            if (c["against"].IsDefined() == c["measured"].IsDefined())
                fatal(file, wc + ": give one of 'against' (a published source) or 'measured' (the machine and program)");
            C.source = c["against"].IsDefined() ? "against " + word(c["against"], file, wc + ": against")
                                                : "measured on " + word(c["measured"], file, wc + ": measured");
            C.quantity = word(c["quantity"], file, wc + ": quantity");
            C.tol = number(c["tolerance_pct"], file, wc + ": tolerance_pct");
            C.result = word(c["result"], file, wc + ": result");
            if (C.result != "pass" && C.result != "miss" && C.result != "partial") fatal(file, wc + ": result is pass, miss or partial");
            C.value = word(c["value"], file, wc + ": value");
            C.release = word(c["release"], file, wc + ": release");
            if (!c["range"].IsSequence() || c["range"].size() == 0) fatal(file, wc + ": range must list at least one configuration key");
            for (const auto& g : c["range"]) {
                onlyFields(g, {"key", "values", "min", "max", "absent"}, file, wc + ", a range entry");
                Range R;
                R.key = word(g["key"], file, wc + ": range key");
                if (!known(R.key)) fatal(file, wc + ": range key '" + R.key + "' is not a configuration key of this simulator");
                if (g["values"].IsDefined()) {
                    if (g["min"].IsDefined() || g["max"].IsDefined()) fatal(file, wc + ", " + R.key + ": give values, or min and max, not both");
                    if (!g["values"].IsSequence() || g["values"].size() == 0) fatal(file, wc + ", " + R.key + ": values must be a list of at least one");
                    for (const auto& v : g["values"]) R.values.push_back(word(v, file, wc + ", " + R.key + ": a value"));
                } else {
                    if (g["min"].IsDefined()) { R.hasMin = true; R.min = number(g["min"], file, wc + ", " + R.key + ": min"); }
                    if (g["max"].IsDefined()) { R.hasMax = true; R.max = number(g["max"], file, wc + ", " + R.key + ": max"); }
                    if (!R.hasMin && !R.hasMax) fatal(file, wc + ", " + R.key + ": give values, or min and/or max");
                    if (R.hasMin && R.hasMax && R.min > R.max) fatal(file, wc + ", " + R.key + ": min is above max");
                }
                if (g["absent"].IsDefined()) {
                    const std::string a = word(g["absent"], file, wc + ", " + R.key + ": absent");
                    if (a == "inside") R.absentInside = true;
                    else if (a == "outside") R.absentInside = false;
                    else fatal(file, wc + ", " + R.key + ": absent is inside or outside");
                }
                C.range.push_back(R);
            }
            P.checks.push_back(C);
        }
        r.parts.push_back(P);
    }
    return r;
}

/* the places a dotted key has in the configuration: (the path with list indices, the node; undefined = not set). A "[]"
 * segment takes every element of the list; for a host record only the hosts that name its preset. */
void collect(const YAML::Node& n, const std::vector<std::string>& segs, size_t i, const std::string& path, const std::string& kind,
             const std::string& preset, std::vector<std::pair<std::string, YAML::Node>>& out) {
    auto rest = [&](size_t from) {
        std::string p = path;
        for (size_t k = from; k < segs.size(); ++k) p += (segs[k] == "[]") ? std::string("[]") : (p.empty() ? "" : ".") + segs[k];
        return p;
    };
    if (i == segs.size()) { out.emplace_back(path, n); return; }
    if (!n.IsDefined() || n.IsNull()) { out.emplace_back(rest(i), YAML::Node(YAML::NodeType::Undefined)); return; }
    if (segs[i] == "[]") {
        if (!n.IsSequence()) { out.emplace_back(rest(i), YAML::Node(YAML::NodeType::Undefined)); return; }
        for (size_t k = 0; k < n.size(); ++k) {
            const YAML::Node e = n[k];
            if (kind == "host" && path == "system.hosts" && !(e["preset"].IsDefined() && e["preset"].IsScalar() && e["preset"].Scalar() == preset)) continue;
            collect(e, segs, i + 1, path + "[" + std::to_string(k) + "]", kind, preset, out);
        }
        return;
    }
    const std::string p = path + (path.empty() ? "" : ".") + segs[i];
    if (!n.IsMap()) { out.emplace_back(rest(i), YAML::Node(YAML::NodeType::Undefined)); return; }
    collect(n[segs[i]], segs, i + 1, p, kind, preset, out);
}
std::vector<std::string> split(const std::string& key) {   // "system.hosts[].num_cores" -> system, hosts, [], num_cores
    std::vector<std::string> out;
    std::stringstream ss(key);
    std::string seg;
    while (std::getline(ss, seg, '.')) {
        if (seg.size() > 2 && seg.compare(seg.size() - 2, 2, "[]") == 0) { out.push_back(seg.substr(0, seg.size() - 2)); out.push_back("[]"); }
        else out.push_back(seg);
    }
    return out;
}
std::string describe(const Range& g) {
    std::ostringstream o;
    if (!g.values.empty()) {
        for (size_t k = 0; k < g.values.size(); ++k) o << (k ? ", " : "") << g.values[k];
    } else {
        if (g.hasMin && g.hasMax) o << g.min << " to " << g.max;
        else if (g.hasMin) o << "at least " << g.min;
        else o << "at most " << g.max;
    }
    return o.str();
}
/* true when inside; else `what` says what the configuration gives */
bool inside(const Range& g, const YAML::Node& v, std::string& what) {
    if (!v.IsDefined() || v.IsNull()) { what = "is not set (the preset's or the default value)"; return g.absentInside; }
    if (!v.IsScalar()) { what = "is not one value"; return false; }
    const std::string s = v.Scalar();
    what = "= " + s;
    if (!g.values.empty()) {
        for (const auto& x : g.values) if (lower(x) == lower(s)) return true;
        return false;
    }
    double d = 0.0;
    if (!toNumber(s, d)) return false;
    return !(g.hasMin && d < g.min) && !(g.hasMax && d > g.max);
}
std::string relName(const std::string& file) {
    const std::string root = pimid::params::paramsDir() + "/";
    return file.compare(0, root.size(), root) == 0 ? "params/" + file.substr(root.size()) : file;
}

}  // namespace

void noteRecord(const std::string& file) {
    const std::string root = pimid::params::paramsDir() + "/";
    if (file.compare(0, root.size(), root) != 0) return;
    const std::string rel = file.substr(root.size());
    const size_t s = rel.find('/');
    if (s == std::string::npos) return;
    const std::string kind = rel.substr(0, s);
    std::string preset = rel.substr(s + 1);
    if (preset.size() > 5 && preset.compare(preset.size() - 5, 5, ".yaml") == 0) preset.resize(preset.size() - 5);
    if (g_usedIds.insert(kind + "/" + preset).second) g_used.emplace_back(kind, preset);
}

void setConfig(const YAML::Node& root, const std::function<bool(const std::string&)>& knownKey) {
    g_cfg = YAML::Clone(root);
    g_set = true;
    const YAML::Node sim = root["simulation"];
    if (sim.IsDefined() && sim.IsMap() && sim["validity_report"].IsDefined()) {
        const YAML::Node v = sim["validity_report"];
        const std::string w = v.IsScalar() ? lower(v.Scalar()) : std::string("(not a word)");
        if (w == "on" || w == "true") g_on = true;
        else if (w == "off" || w == "false") g_on = false;
        else {
            std::cerr << "[config] FATAL: simulation.validity_report is on or off, not " << w << "." << std::endl;
            std::exit(2);
        }
    }
    if (!g_on) return;
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(pimid::params::paramsDir()) / "validity";
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    std::vector<fs::path> files;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec) && it->path().extension() == ".yaml") files.push_back(it->path());
    std::sort(files.begin(), files.end());
    for (const auto& f : files) {
        const fs::path rel = f.lexically_relative(dir);
        auto b = rel.begin();
        const std::string kind = b->string();
        fs::path rest;
        for (++b; b != rel.end(); ++b) rest /= *b;
        std::string preset = rest.string();
        if (preset.size() <= 5) fatal(f.string(), "a validation record lies at params/validity/<kind>/<preset>.yaml");
        preset.resize(preset.size() - 5);
        g_rec[kind + "/" + preset] = load(f.string(), kind, preset, knownKey);
    }
}

void report(std::ostream& os) {
    if (!g_set || !g_on || g_done) return;
    g_done = true;
    size_t withRecord = 0, warnings = 0;
    for (const auto& u : g_used) {
        const std::string id = u.first + "/" + u.second;
        const auto it = g_rec.find(id);
        if (it == g_rec.end()) { os << "[validity] " << id << ": no validation record" << std::endl; continue; }
        withRecord++;
        const Record& R = it->second;
        size_t nc = 0;
        for (const auto& p : R.parts) nc += p.checks.size();
        os << "[validity] " << id << ": " << R.parts.size() << " part(s), " << nc << " check(s) (" << relName(R.file) << ")" << std::endl;
        for (const auto& p : R.parts) {
            for (const auto& c : p.checks) {
                os << "[validity]   " << p.name << ": " << c.test << " (" << c.sha.substr(0, 8) << "): " << c.result << "; " << c.quantity << " "
                   << c.value << ", tolerance " << c.tol << " %; " << c.source << "; release " << c.release << std::endl;
                for (const auto& g : c.range) {
                    std::vector<std::pair<std::string, YAML::Node>> at;
                    collect(g_cfg, split(g.key), 0, "", u.first, u.second, at);
                    for (const auto& a : at) {
                        std::string what;
                        if (inside(g, a.second, what)) continue;
                        warnings++;
                        os << "[validity]   WARNING: " << a.first << " " << what << ", outside what " << c.test << " checked for " << p.name << " ("
                           << describe(g) << ")" << std::endl;
                    }
                }
            }
        }
    }
    os << "[validity] " << withRecord << " of " << g_used.size() << " parameter record(s) this run read carry a validation record; "
       << warnings << " warning(s)" << std::endl;
}

}  // namespace validity
}  // namespace pimid
