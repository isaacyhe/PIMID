/** (1.14.16) Per-ISA micro-op profile: the latency, execution ports and
 * non-pipelined occupancy of each instruction class, plus the accumulate
 * forwarding latency of the multiply-accumulate/FMA classes.
 *
 * A profile gives a reference core's instruction timings only; core size
 * (issue width, ROB, queues, predictor, caches) is the run's configuration.
 *
 * The profile belongs to the core model that executes a micro-op, not to the
 * decoder: a block's DynUop stream is shared by the in-order and the
 * out-of-order core, and the two cores carry their own profile. A decoder
 * therefore tags a class-based micro-op with the class in DynUop::pad
 * (bit 0..5) and the accumulator flag in bit 6; the core replaces the
 * micro-op's inline latency/port/occupancy with the entry of its profile.
 * (1.14.17) The x86-64 decoder tags its micro-ops the same way. A micro-op
 * with pad == 0 keeps its inline values (a zsim configuration that names no
 * profile).
 *
 * The class numbers are the wire format between PIMID and zsim: PIMID emits
 * one `NAME:latency:ports:occupancy:acc` item per class the profile lists,
 * and this parser fills a class it omits from GENERIC. (1.14.17) A leading
 * `FUSE:0:0:0:0:bits` item states the model's documented micro-op rules:
 * bit 0 = micro-fusion of a load+op pair, bit 1 = macro-fusion of a
 * flag-setting instruction + Jcc pair. The values come from
 * params/isa/<isa>.yaml, which names the public document behind each number.
 *
 * ASCII only. SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ISA_PROFILE_H_
#define ISA_PROFILE_H_

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

namespace isaprofile {

/* Class ids 1..COUNT-1. 0 is "no profile class": the micro-op carries its
 * own latency/port/occupancy (a configuration that names no profile). */
enum Class {
    ALU = 1, MOV, LEA, IMUL, IDIV, FADD, FMUL, FDIV, FMA, VECMOV, VECALU,
    BRANCH, NOP, FENCE, GENERIC,
    IMULH, FADDS, FADDD, FMULS, FMULD, FMAS, FMAD, FDIVS, FDIVD, FSQRTS,
    FSQRTSD, CONVERT, FCMP, LOAD, STORE, STORE_DATA, MAC,
    /* (1.14.17) x86-64 instruction forms whose timing differs from the
     * class that used to carry them: integer shift/rotate, vector shift,
     * packed-integer multiply, a GPR<->XMM move (movd/movq) and a
     * conditional move. */
    SHIFT, VECSHIFT, VECMUL, XGMOV, CMOV,
    COUNT
};

/* Wire-format names, indexed by Class. Entry 0 is unused. */
static const char* const kClassNames[COUNT] = {
    "", "ALU", "MOV", "LEA", "IMUL", "IDIV", "FADD", "FMUL", "FDIV", "FMA",
    "VECMOV", "VECALU", "BRANCH", "NOP", "FENCE", "GENERIC", "IMULH",
    "FADDS", "FADDD", "FMULS", "FMULD", "FMAS", "FMAD", "FDIVS", "FDIVD",
    "FSQRTS", "FSQRTSD", "CONVERT", "FCMP", "LOAD", "STORE", "STORE_DATA",
    "MAC", "SHIFT", "VECSHIFT", "VECMUL", "XGMOV", "CMOV"
};

/* DynUop::pad: bits 0..5 class, bit 6 accumulator flag. */
static const uint8_t kClassMask = 0x3f;
static const uint8_t kAccFlag = 0x40;

static inline uint8_t padOf(uint8_t cls, bool acc = false) {
    return (uint8_t)((cls & kClassMask) | (acc ? kAccFlag : 0));
}
static inline uint8_t padClass(uint8_t pad) { return (uint8_t)(pad & kClassMask); }
static inline bool padAcc(uint8_t pad) { return (pad & kAccFlag) != 0; }

/* (1.14.20) The explicit x86-64 fences, flushes and microcoded state
 * instructions of the 0F AE group, carried in DynUop::fkind. 0 is no kind:
 * the lock-prefixed or atomic fence keeps the behaviour of the earlier
 * releases. The kinds before FK_PRICED each have a residual cost in the
 * profile (`fence_cycles`); LDMXCSR and STMXCSR are plain loads and stores
 * and are kinds only for the debug census. */
enum FenceKind {
    FK_NONE = 0, FK_LFENCE, FK_MFENCE, FK_SFENCE, FK_CLFLUSH, FK_CLFLUSHOPT,
    FK_CLWB, FK_XSAVE, FK_XRSTOR,
    FK_PRICED,
    FK_LDMXCSR = FK_PRICED, FK_STMXCSR,
    FK_COUNT
};

/* Lower-case names (the profile's `fence_cycles` keys and the census print),
 * indexed by FenceKind. */
static const char* const kFenceNames[FK_COUNT] = {
    "", "lfence", "mfence", "sfence", "clflush", "clflushopt", "clwb", "xsave", "xrstor",
    "ldmxcsr", "stmxcsr"
};

/* The wire name of a kind's residual cost: FC_<UPPER CASE NAME>. */
static inline int fenceKindOfWire(const char* name) {
    if (strncmp(name, "FC_", 3) != 0) return 0;
    for (int k = 1; k < FK_PRICED; k++) {
        const char* n = kFenceNames[k];
        const char* w = name + 3;
        size_t i = 0;
        for (; n[i] && w[i]; i++) if ((char)(n[i] - 'a' + 'A') != w[i]) break;
        if (!n[i] && !w[i]) return k;
    }
    return 0;
}

/* (1.14.20) The PIMID_DEBUG_CHECKS census of the explicit fences and
 * flushes: instructions decoded (once per translated block) and micro-ops
 * executed by a core model, per kind. The counters are plain process-wide
 * counts (one definition for the whole library) and are printed only under
 * PIMID_DEBUG_CHECKS. `locked` counts the lock-prefixed atomic fences, which
 * are not a kind. */
struct FenceCensus {
    uint64_t decoded[FK_COUNT];
    uint64_t executed[FK_COUNT];
    uint64_t locked;
};
inline FenceCensus g_fenceCensus;
static inline void fenceCount(uint64_t& c) { __atomic_fetch_add(&c, 1, __ATOMIC_RELAXED); }

/* One core model's table. Entries are indexed by Class; 0 is unused.
 * (1.14.16) The port mask is 32 bits: the Cortex-X925's 23 issue pipelines
 * are p0..p22. (1.14.17) Golden Cove names p0..p11, Skymont p0..p29. */
struct Model {
    uint8_t lat[64];
    uint32_t ports[64];
    uint8_t slots[64];
    uint8_t acc[64];
    /* (1.14.16) A class named by the profile (present) or filled in from
     * GENERIC. Optional entries such as STORE_DATA are present only where
     * the core model splits stores. */
    bool present[64];
    /* (1.14.17) The model's documented micro-op rules (the FUSE item). */
    bool microFusion;
    bool macroFusion;
    /* (1.14.20) The residual cost of an explicit fence, flush or microcoded
     * state instruction, per FenceKind: cycles beyond what the pipeline
     * mechanics of the core model produce (the FC_ items). 0 = none. */
    uint16_t fenceCycles[FK_PRICED];

    void clear() {
        memset(lat, 0, sizeof(lat));
        memset(ports, 0, sizeof(ports));
        memset(slots, 0, sizeof(slots));
        memset(acc, 0, sizeof(acc));
        memset(present, 0, sizeof(present));
        microFusion = false;
        macroFusion = false;
        memset(fenceCycles, 0, sizeof(fenceCycles));
    }

    /* The shipped x86-64 table (external/zsim/src/x86_decoder.h classInfo,
     * unchanged since 1.12): the fallback for a zsim configuration that
     * names no profile. PIMID always emits one. */
    void x86Defaults() {
        clear();
        set(ALU, 1, 0x0b, 0, 0); set(MOV, 1, 0x0b, 0, 0); set(LEA, 1, 0x03, 0, 0);
        set(IMUL, 3, 0x01, 0, 0); set(IDIV, 20, 0x01, 9, 0);
        set(FADD, 3, 0x02, 0, 0); set(FMUL, 5, 0x01, 0, 0); set(FDIV, 20, 0x01, 9, 0);
        set(FMA, 5, 0x03, 0, 0); set(VECMOV, 1, 0x0b, 0, 0); set(VECALU, 3, 0x02, 0, 0);
        set(BRANCH, 1, 0x20, 0, 0); set(NOP, 1, 0x0b, 0, 0); set(FENCE, 1, 0x0b, 0, 0);
        set(GENERIC, 1, 0x0b, 0, 0);
        /* (1.14.17) The classes the x86-64 decoder now tags, at the values
         * the inline table carried for the same instruction forms. */
        set(FADDS, 3, 0x02, 0, 0); set(FADDD, 3, 0x02, 0, 0);
        set(FMULS, 5, 0x01, 0, 0); set(FMULD, 5, 0x01, 0, 0);
        set(FMAS, 5, 0x03, 0, 0); set(FMAD, 5, 0x03, 0, 0);
        set(FDIVS, 20, 0x01, 9, 0); set(FDIVD, 20, 0x01, 9, 0);
        set(FSQRTS, 20, 0x01, 9, 0); set(FSQRTSD, 20, 0x01, 9, 0);
        set(CONVERT, 3, 0x02, 0, 0); set(FCMP, 3, 0x02, 0, 0);
        set(SHIFT, 1, 0x0b, 0, 0); set(VECSHIFT, 3, 0x02, 0, 0);
        set(VECMUL, 5, 0x01, 0, 0); set(XGMOV, 1, 0x0b, 0, 0);
        set(CMOV, 1, 0x0b, 0, 0);
        set(LOAD, 1, 0x04, 0, 0); set(STORE, 1, 0x10, 0, 0);
        /* The x86-64 decoder emits one UOP_STORE carrying address and data;
         * STORE_DATA is named only by a model that documents the split. */
        set(STORE_DATA, 1, 0x10, 0, 0);
        /* Classes the x86-64 decoder does not use take the GENERIC row when a
         * profile omits them; x86Defaults is complete for the class ids the
         * decoder can emit. Other ids stay 0 and are never addressed. */
    }

    void set(uint8_t cls, uint8_t latency, uint32_t portMask, uint8_t occupancy, uint8_t accLat) {
        lat[cls] = latency; ports[cls] = portMask; slots[cls] = occupancy; acc[cls] = accLat;
    }

    /* Parse "NAME:lat:ports:occupancy:acc,NAME:..." (the PIMID emitter's
     * format). A class the text omits takes GENERIC's entry; GENERIC must be
     * present. */
    bool parse(const char* text, char* err, size_t errLen) {
        clear();
        if (!text || !text[0]) { snprintf(err, errLen, "empty profile"); return false; }
        bool seen[COUNT];
        memset(seen, 0, sizeof(seen));
        const char* p = text;
        while (*p) {
            const char* comma = strchr(p, ',');
            size_t n = comma ? (size_t)(comma - p) : strlen(p);
            if (n == 0 || n >= 128) { snprintf(err, errLen, "bad profile item length"); return false; }
            char item[128];
            memcpy(item, p, n); item[n] = 0;
            char* save = nullptr;
            char* name = strtok_r(item, ":", &save);
            char* slat = strtok_r(nullptr, ":", &save);
            char* sport = strtok_r(nullptr, ":", &save);
            char* socc = strtok_r(nullptr, ":", &save);
            char* saccl = strtok_r(nullptr, ":", &save);
            char* sextra = strtok_r(nullptr, ":", &save);
            if (!name || !slat || !sport || !socc || !saccl || (sextra && strtok_r(nullptr, ":", &save))) {
                snprintf(err, errLen, "profile item '%s' is not NAME:lat:ports:occupancy:acc", item); return false;
            }
            if (strcmp(name, "FUSE") == 0) {
                /* (1.14.17) The model's micro-op rules: bit 0 micro-fusion,
                 * bit 1 macro-fusion. The other four fields are zero. */
                if (!sextra) { snprintf(err, errLen, "FUSE item lacks its flag field"); return false; }
                const long bits = strtol(sextra, nullptr, 0);
                if (bits < 0 || bits > 255) { snprintf(err, errLen, "FUSE flags outside 0..255"); return false; }
                microFusion = (bits & 1) != 0;
                macroFusion = (bits & 2) != 0;
                p = comma ? comma + 1 : p + n;
                continue;
            }
            if (const int fk = fenceKindOfWire(name)) {
                /* (1.14.20) The residual cost of a fence kind, in cycles; the
                 * other four fields are zero. */
                if (!sextra) { snprintf(err, errLen, "%s item lacks its cycles field", name); return false; }
                const long cyc = strtol(sextra, nullptr, 0);
                if (cyc < 0 || cyc > 65535) { snprintf(err, errLen, "%s cycles outside 0..65535", name); return false; }
                fenceCycles[fk] = (uint16_t)cyc;
                p = comma ? comma + 1 : p + n;
                continue;
            }
            if (sextra) { snprintf(err, errLen, "class '%s' has an extra field", name); return false; }
            int cls = -1;
            for (int c = 1; c < COUNT; c++) if (strcmp(name, kClassNames[c]) == 0) { cls = c; break; }
            if (cls < 0) { snprintf(err, errLen, "unknown class '%s'", name); return false; }
            if (seen[cls]) { snprintf(err, errLen, "class '%s' appears twice", name); return false; }
            const long lat = strtol(slat, nullptr, 0), port = strtol(sport, nullptr, 0);
            const long occ = strtol(socc, nullptr, 0), acc = strtol(saccl, nullptr, 0);
            if (lat < 0 || lat > 255 || port <= 0 || port > 0xffffffffL || occ < 0 || occ > 255 || acc < 0 || acc > 255) {
                snprintf(err, errLen, "class '%s' has a value outside its range (ports 1..0xffffffff)", name); return false;
            }
            set((uint8_t)cls, (uint8_t)lat, (uint32_t)port, (uint8_t)occ, (uint8_t)acc);
            seen[cls] = true;
            present[cls] = true;
            p = comma ? comma + 1 : p + n;
        }
        if (!seen[GENERIC]) { snprintf(err, errLen, "class 'GENERIC' is missing"); return false; }
        for (int c = 1; c < COUNT; c++) {
            if (seen[c]) continue;
            lat[c] = lat[GENERIC]; ports[c] = ports[GENERIC];
            slots[c] = slots[GENERIC]; acc[c] = acc[GENERIC];
        }
        return true;
    }
};

/* (1.14.16) The run's two resolved tables. PIMID emits one profile per core
 * model for the run (the ISA is run-wide), so the tables live once per process
 * rather than in every core object: adding them to the core objects would
 * move every core's heap layout for the x86-64 runs too, which must not
 * change. A core of a type reads its table here; init.cpp parses the group's
 * `isaProfile` key into it before the first core of that type is built. */
/* (1.14.20) The two accessors have external linkage (`inline`, not `static inline`): a `static inline` function is a
 * separate function with its own function-local table in every translation unit that includes this header. The core
 * parsed the profile into its own unit's table, while the decoder (x86_decoder.h, in the plugin's unit) read the plugin
 * unit's table, which nothing parses, so its micro_fusion and macro_fusion always read false. With one definition for
 * the library the decoder and the cores read the one table the core parsed. */
inline Model& inOrderModel() {
    static Model m;
    static bool once = false;
    if (!once) { m.x86Defaults(); once = true; }
    return m;
}
inline Model& oooModel() {
    static Model m;
    static bool once = false;
    if (!once) { m.x86Defaults(); once = true; }
    return m;
}

/* Effective ready cycle of an accumulator source: the unit forwards the
 * accumulator `acc` cycles after the producer issued, while the full result
 * is ready `lat` cycles after it issued. A class with acc == 0 (or acc >= lat)
 * has no late path and is ready at `ready`. */
static inline uint64_t accReady(uint64_t ready, uint8_t lat, uint8_t acc) {
    if (acc == 0 || acc >= lat) return ready;
    const uint64_t d = (uint64_t)(lat - acc);
    return ready > d ? ready - d : 0;
}

}  // namespace isaprofile

#endif  // ISA_PROFILE_H_
