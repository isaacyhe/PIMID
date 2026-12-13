#ifndef PIMID_COMPONENT_TABLE_H
#define PIMID_COMPONENT_TABLE_H

/* (1.14.21) power.component_table: measured or synthesised numbers for chosen components.
 *
 * A table file names components the power model already prices and gives, for each, an area, a leakage and a dynamic
 * energy per event. Where an entry matches a component of the run, its value REPLACES the model's value for that
 * component (and every total that includes it follows); a field the entry leaves out keeps the model's value. The
 * table is final: no factor the model would apply to the component (the DRAM-process factors, the pitch penalty, the
 * power-gating residency) is applied to it. Timing never changes. The file format and the rules are in docs/power.md
 * ("External per-component numbers").
 *
 * This header holds the table's data, its name vocabulary and its checks. The YAML reader is in main.cpp; the
 * matching to the run's components and the replacement are in src/power/mcpat_wrapper.cpp. */

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace pimid {

enum class CtClass : int {
    PE_WHOLE = 0,       // pe.<class>: the whole processing element (logic and SRAM)
    PE_LOGIC,           // pe.<class>.logic
    PE_SRAM,            // pe.<class>.sram: the instruction store / L1I and the data store / scratchpad / L1D arrays
    NOC_ROUTER,         // noc.router
    NOC_NI,             // noc.network_interface
    NOC_LINK,           // noc.link
    NOC_BUS_ARBITER,    // noc.bus_arbiter
    BRIDGE_HOST_DEVICE  // bridge.host_device: the host-device link controller
};

struct CtEntry {
    std::string name;           // as canonicalised, e.g. "pe.alu_core.sram"
    CtClass cls = CtClass::PE_WHOLE;
    int pe_class = -1;          // 0 alu_core, 1 in_order, 2 ooo (pe.* only)
    int level = -1;             // hierarchy level 0..6 (noc.* only); -1 = every level
    int ports = -1;             // router port count (noc.router only); -1 = any
    std::string instance;       // one McPAT instance by the name the run prints (noc.*, e.g. L1_bank_grid_links); "" = any
    std::string node;           // "" = every node
    bool has_area = false, has_dyn = false, has_leak = false;
    double area_mm2 = 0.0;      // per instance
    double dyn_pj = 0.0;        // per event
    double leak_mw = 0.0;       // per instance, subthreshold and gate together
    std::string event;          // the event dyn_pj is per (canonical)
    std::string source;         // free text
};

class ComponentTable {
public:
    std::vector<CtEntry> entries;
    std::string path;
    mutable std::vector<char> matched;      // per entry: some run component took it
    mutable std::vector<char> warned;       // per entry: the "matches nothing" warning was printed

    bool empty() const { return entries.empty(); }

    /* the component-name vocabulary; false with a message on an unknown name */
    static bool parseName(const std::string& in, CtClass& cls, int& pe_class, std::string& canon, std::string& err) {
        auto lower = [](std::string s) { for (auto& c : s) c = (char)std::tolower((unsigned char)c); return s; };
        const std::string s = lower(in);
        static const struct { const char* word; int idx; } kPe[] = {
            {"alu_core", 0}, {"in_order", 1}, {"in_order_core", 1}, {"ooo", 2}, {"ooo_core", 2} };
        if (s.rfind("pe.", 0) == 0) {
            std::string rest = s.substr(3), part;
            const size_t dot = rest.find('.');
            if (dot != std::string::npos) { part = rest.substr(dot + 1); rest = rest.substr(0, dot); }
            for (const auto& k : kPe) {
                if (rest != k.word) continue;
                pe_class = k.idx;
                static const char* kCanon[] = {"alu_core", "in_order", "ooo"};
                if (part.empty())        cls = CtClass::PE_WHOLE;
                else if (part == "logic") cls = CtClass::PE_LOGIC;
                else if (part == "sram")  cls = CtClass::PE_SRAM;
                else { err = "'" + in + "': a PE has the parts 'logic' and 'sram' (or none, for the whole PE)"; return false; }
                canon = std::string("pe.") + kCanon[k.idx] + (part.empty() ? "" : "." + part);
                return true;
            }
            err = "'" + in + "': the PE classes are alu_core, in_order, ooo";
            return false;
        }
        pe_class = -1;
        if (s == "noc.router")            { cls = CtClass::NOC_ROUTER;        canon = s; return true; }
        if (s == "noc.network_interface") { cls = CtClass::NOC_NI;            canon = s; return true; }
        if (s == "noc.link")              { cls = CtClass::NOC_LINK;          canon = s; return true; }
        if (s == "noc.bus_arbiter")       { cls = CtClass::NOC_BUS_ARBITER;   canon = s; return true; }
        if (s == "bridge.host_device")    { cls = CtClass::BRIDGE_HOST_DEVICE; canon = s; return true; }
        err = "'" + in + "' is not a component this build prices. Known: pe.<alu_core|in_order|ooo>[.logic|.sram], "
              "noc.router, noc.network_interface, noc.link, noc.bus_arbiter, bridge.host_device";
        return false;
    }

    /* the events a class's dynamic energy can be per; the first is the default text in messages */
    static const char* eventsOf(CtClass c) {
        switch (c) {
            case CtClass::PE_WHOLE: case CtClass::PE_LOGIC: return "instruction";
            case CtClass::PE_SRAM: return "access";
            case CtClass::NOC_ROUTER: case CtClass::NOC_NI: case CtClass::NOC_LINK: return "flit";
            case CtClass::NOC_BUS_ARBITER: return "grant";
            case CtClass::BRIDGE_HOST_DEVICE: return "bit, byte";
        }
        return "";
    }
    static bool eventOk(CtClass c, const std::string& ev) {
        if (c == CtClass::BRIDGE_HOST_DEVICE) return ev == "bit" || ev == "byte";
        return ev == eventsOf(c);
    }

    /* a hierarchy level named by a word, by its index, or as L<n> / L<n>_<word>; -1 if it is none of them */
    static int levelFromWord(const std::string& in) {
        std::string s;
        for (char c : in) s += (char)std::tolower((unsigned char)c);
        if (s.size() >= 2 && s[0] == 'l' && std::isdigit((unsigned char)s[1])) s = s.substr(1);
        if (!s.empty() && std::isdigit((unsigned char)s[0])) {
            const int d = s[0] - '0';
            if (d >= 0 && d <= 6 && (s.size() == 1 || s[1] == '_')) return d;
            return -1;
        }
        static const struct { const char* w; int l; } kW[] = {
            {"subarray", 0}, {"subbank", 0}, {"mat", 0}, {"bank", 1}, {"bank_group", 2}, {"bankgroup", 2},
            {"chip", 3}, {"rank", 4}, {"channel", 5}, {"system", 6} };
        for (const auto& k : kW) if (s == k.w) return k.l;
        return -1;
    }

    /* Add a checked entry: duplicates are refused (the same component with the same qualifiers). */
    bool add(const CtEntry& e, std::string& err) {
        for (const auto& o : entries)
            if (o.name == e.name && o.level == e.level && o.ports == e.ports && o.instance == e.instance && o.node == e.node) {
                err = "'" + e.name + "' is given twice with the same qualifiers (level, ports, instance, node)";
                return false;
            }
        entries.push_back(e);
        matched.assign(entries.size(), 0);
        warned.assign(entries.size(), 0);
        return true;
    }

    /* what a run line says about an entry */
    static std::string describe(const CtEntry& e) {
        std::string s = e.name;
        if (e.level >= 0) s += " level " + std::to_string(e.level);
        if (e.ports >= 0) s += " ports " + std::to_string(e.ports);
        if (!e.instance.empty()) s += " instance " + e.instance;
        if (!e.node.empty()) s += " node " + e.node;
        return s;
    }

    /* FNV-1a over everything that changes a priced number: part of the McPAT result's input fingerprint. */
    uint64_t fingerprint() const {
        uint64_t h = 1469598103934665603ULL;
        auto b = [&](const void* p, size_t n) {
            const unsigned char* c = static_cast<const unsigned char*>(p);
            for (size_t i = 0; i < n; i++) { h ^= c[i]; h *= 1099511628211ULL; }
        };
        for (const auto& e : entries) {
            const int v[4] = {(int)e.cls, e.pe_class, e.level, e.ports};
            b(v, sizeof v);
            const char f[3] = {(char)e.has_area, (char)e.has_dyn, (char)e.has_leak};
            b(f, sizeof f);
            b(&e.area_mm2, sizeof e.area_mm2); b(&e.dyn_pj, sizeof e.dyn_pj); b(&e.leak_mw, sizeof e.leak_mw);
            b(e.event.data(), e.event.size()); b(e.node.data(), e.node.size()); b(e.instance.data(), e.instance.size());
        }
        return h;
    }
};

/* The one table of the run, filled once when the configuration is read (main.cpp). */
inline ComponentTable& componentTable() { static ComponentTable t; return t; }

}  // namespace pimid

#endif  // PIMID_COMPONENT_TABLE_H
