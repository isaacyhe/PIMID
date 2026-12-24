#ifndef PIMID_LTAGE_H_
#define PIMID_LTAGE_H_
/* (1.14.27) L-TAGE, a published long-history conditional branch predictor: A. Seznec, "The L-TAGE Branch Predictor",
 * Journal of Instruction-Level Parallelism 9 (2007). Table 1 gives the tables below (241.5 Kbit), section 3.1 the loop
 * predictor (256 entries, 4-way, 52 bits each, 13 Kbit), sections 2.1 and 2.2 the prediction and the update.
 * A processor of today has a predictor of this kind (a history of hundreds of branches), but its maker does not publish it:
 * this is the published design, not one processor's.
 * Simplified against the paper: one history per core (the paper keeps the kernel's and the user's apart), and the tables are
 * updated at the prediction, as the model's own predictor is. */
#include <stdint.h>
#include <string.h>

class LTage {
    private:
        static const int M = 12;                 // tagged tables 1..M
        static const uint32_t BASE_LOG = 14;     // 16K prediction bits; one hysteresis bit for 4 of them
        static const uint32_t HIST = 1024;       // ring of outcomes, longer than the longest history
        static const uint32_t RESET_LOG = 19;    // the useful counters are halved every 512K branches
        static int hlen(int i) { static const int v[M + 1] = {0, 4, 6, 10, 16, 25, 40, 64, 101, 160, 254, 403, 640}; return v[i]; }
        static int lg(int i)   { static const int v[M + 1] = {0, 10, 10, 11, 11, 11, 11, 10, 10, 10, 10, 9, 9}; return v[i]; }
        static int tw(int i)   { static const int v[M + 1] = {0, 7, 7, 8, 8, 9, 10, 11, 12, 12, 13, 14, 15}; return v[i]; }

        struct Entry { int8_t ctr; uint8_t u; uint16_t tag; };
        struct Folded {   // a history of len outcomes folded to width bits, kept up to date one outcome at a time
            uint32_t comp; int len, width, out;
            void init(int l, int w) { comp = 0; len = l; width = w; out = l % w; }
            void update(const uint8_t* h, uint32_t p) {
                comp = (comp << 1) | h[p & (HIST - 1)];
                comp ^= (uint32_t)h[(p + len) & (HIST - 1)] << out;
                comp ^= comp >> width;
                comp &= (1u << width) - 1;
            }
        };
        struct Loop { uint16_t niter, cur, tag; uint8_t conf, age; };

        uint8_t basePred[1u << BASE_LOG], baseHyst[1u << (BASE_LOG - 2)];
        Entry table[M + 1][1u << 11];
        Folded fi[M + 1], ft0[M + 1], ft1[M + 1];
        uint8_t ghist[HIST]; uint32_t gp;
        uint32_t phist;                          // 16 branches, one address bit each
        int useAlt;                              // USE_ALT_ON_NA, 4 bits
        uint32_t rnd, tick;
        Loop loop[64][4];

        static int8_t sat(int8_t c, bool up) { return up ? (c < 3 ? c + 1 : 3) : (c > -4 ? c - 1 : -4); }
        static uint64_t mix(uint64_t pc) { return pc ^ (pc >> 1); }   // x86 instructions have no alignment

        void history(uint64_t pc, bool taken) {
            gp = (gp - 1) & (HIST - 1);
            ghist[gp] = taken ? 1 : 0;
            phist = ((phist << 1) | ((uint32_t)mix(pc) & 1)) & 0xffff;
            for (int i = 1; i <= M; i++) { fi[i].update(ghist, gp); ft0[i].update(ghist, gp); ft1[i].update(ghist, gp); }
        }
        uint32_t index(uint64_t p, int i) const {
            const int l = lg(i);
            uint32_t path = phist & ((1u << (hlen(i) < 16 ? hlen(i) : 16)) - 1);
            path ^= path >> l; path = (path << (i % l)) ^ (path >> (l - i % l));
            return (uint32_t)(p ^ (p >> (l > i ? l - i + 1 : i - l + 1)) ^ fi[i].comp ^ path) & ((1u << l) - 1);
        }
        uint16_t tagOf(uint64_t p, int i) const { return (uint16_t)((p ^ ft0[i].comp ^ (ft1[i].comp << 1)) & ((1u << tw(i)) - 1)); }

        void baseUpdate(uint32_t b, bool taken, uint64_t& predWrites, uint64_t& hystWrites) {
            int c = (basePred[b] << 1) | baseHyst[b >> 2];
            c = taken ? (c < 3 ? c + 1 : 3) : (c > 0 ? c - 1 : 0);
            basePred[b] = c >> 1; baseHyst[b >> 2] = c & 1;
            predWrites++; hystWrites++;
        }

    public:
        LTage() { coldReset(); }
        void coldReset() {
            memset(basePred, 0, sizeof(basePred)); memset(baseHyst, 1, sizeof(baseHyst));   // weakly not taken
            memset(table, 0, sizeof(table)); memset(ghist, 0, sizeof(ghist)); memset(loop, 0, sizeof(loop));
            gp = 0; phist = 0; useAlt = 0; rnd = 0; tick = 0;
            for (int i = 1; i <= M; i++) { fi[i].init(hlen(i), lg(i)); ft0[i].init(hlen(i), tw(i)); ft1[i].init(hlen(i), tw(i) - 1); }
        }

        /* a jump, a call or a return: the history holds them too (section 3.3.1) */
        void other(uint64_t pc) { history(pc, true); }

        /* predicts and updates; false if mispredicted. The two counts are the base table's writes (prediction, hysteresis). */
        bool predict(uint64_t pc, bool taken, uint64_t& predWrites, uint64_t& hystWrites) {
            const uint64_t p = mix(pc);
            const uint32_t b = (uint32_t)p & ((1u << BASE_LOG) - 1);
            uint32_t ix[M + 1]; uint16_t tg[M + 1];
            int prov = 0, alt = 0;
            for (int i = M; i >= 1; i--) {
                ix[i] = index(p, i); tg[i] = tagOf(p, i);
                if (table[i][ix[i]].tag == tg[i]) { if (!prov) prov = i; else if (!alt) alt = i; }
            }
            const bool basep = basePred[b];
            const bool altp = alt ? table[alt][ix[alt]].ctr >= 0 : basep;
            bool longp = basep, tage = basep, fresh = false;
            if (prov) {
                const int8_t c = table[prov][ix[prov]].ctr;
                longp = c >= 0; fresh = c == 0 || c == -1;
                tage = (!fresh || useAlt < 0) ? longp : altp;
            }

            // the loop predictor: a loop's branch is taken to go on and not taken to leave
            Loop* set = loop[p & 63]; Loop* hit = nullptr;
            const uint16_t lt = (uint16_t)((p >> 6) & 0x3fff);
            for (int w = 0; w < 4 && !hit; w++) if (set[w].age && set[w].tag == lt) hit = &set[w];
            const bool loopSure = hit && hit->conf == 3;
            const bool loopp = loopSure && (uint32_t)hit->cur + 1 != hit->niter;
            const bool pred = loopSure ? loopp : tage;

            // loop update
            if (hit) {
                if (loopSure && loopp != taken) { memset(hit, 0, sizeof(*hit)); hit = nullptr; }   // not a regular loop: free
                else {
                    if (loopSure && hit->age < 255) hit->age++;
                    if (hit->cur < 0x3fff) hit->cur++;
                    if (hit->niter && hit->cur > hit->niter) { hit->niter = 0; hit->conf = 0; }
                    if (!taken) {
                        if (hit->cur == hit->niter) { if (hit->conf < 3) hit->conf++; }
                        else if (hit->niter == 0 && hit->cur < 0x3fff) { hit->niter = hit->cur; hit->conf = 0; }
                        else memset(hit, 0, sizeof(*hit));
                        if (hit->age) hit->cur = 0;
                    }
                }
            } else if (taken) {
                for (int w = 0; w < 4; w++) {
                    if (!set[w].age) { set[w].tag = lt; set[w].niter = 0; set[w].cur = 1; set[w].conf = 0; set[w].age = 255; break; }
                    set[w].age--;
                }
            }

            // TAGE update
            bool allocate = tage != taken && prov < M;
            if (prov && fresh) {
                if (longp == taken) allocate = false;
                if (longp != altp) { if (altp == taken) { if (useAlt < 7) useAlt++; } else if (useAlt > -8) useAlt--; }
            }
            if (allocate) {
                rnd = (rnd + 1) & 3;             // the paper's 2-bit counter: +1 with 1/2, +2 and +3 with 1/4 each
                int from = prov + (rnd < 2 ? 1 : (int)rnd);
                if (from > M) from = M;
                int k = from;
                while (k <= M && table[k][ix[k]].u) k++;
                if (k <= M) { table[k][ix[k]].tag = tg[k]; table[k][ix[k]].ctr = taken ? 0 : -1; table[k][ix[k]].u = 0; }
                else for (int j = prov + 1; j <= M; j++) if (table[j][ix[j]].u) table[j][ix[j]].u--;
            }
            if (prov) {
                Entry& e = table[prov][ix[prov]];
                if (!e.u) { if (alt) table[alt][ix[alt]].ctr = sat(table[alt][ix[alt]].ctr, taken); else baseUpdate(b, taken, predWrites, hystWrites); }
                e.ctr = sat(e.ctr, taken);
                if (longp != altp) { if (longp == taken) { if (e.u < 3) e.u++; } else if (e.u) e.u--; }
            } else baseUpdate(b, taken, predWrites, hystWrites);
            /* section 2.2: one bit of every useful counter is cleared and the two bits change places, which halves the value */
            if ((++tick & ((1u << RESET_LOG) - 1)) == 0)
                for (int i = 1; i <= M; i++) for (uint32_t j = 0; j < (1u << lg(i)); j++) table[i][j].u >>= 1;

            history(pc, taken);
            return pred == taken;
        }
};

#endif  // PIMID_LTAGE_H_
