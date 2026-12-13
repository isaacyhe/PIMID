/* (1.14.21) PuM inference, the detector's own logic.
 *
 * pim.pe.pum.infer: warn watches each alu_core PE's basic-block, load and store
 * calls inside the ROI and reports the regions a PuM unit could have served.
 * This header is the part that has no simulator in it: a stream table fed with
 * the PE's accesses, the grouping of streams that ran together into one loop,
 * and the classification of a loop by what it did to the data.  It reads guest
 * memory only through a reader the caller supplies, changes nothing, and is
 * built and checked on its own (tools/pum_infer_unit.cpp).  The glue that
 * hooks it into the cores and prints is pum_infer.cpp.
 *
 * What is observed.  A load or store call carries an address and no size; a
 * block call carries the block's address and its instruction-class counts, not
 * its opcodes.  So the detector finds the accesses, and asks the data what the
 * loop did:
 *   - a stream is a run of accesses of one kind at consecutive addresses
 *     (the step between the first two accesses is the element size);
 *   - streams that ran together over the same number of elements are one loop;
 *   - a loop with one store stream and 0, 1 or 2 load streams is tested against
 *     the shipped PuM operations on the bytes the streams touched: a constant
 *     fill (init), an equal copy, a bitwise operation, or an integer operation,
 *     each of them over every element at the element width;
 *   - a loop whose data no operation reproduces is not reported.
 * The test is exact over the bytes read, so a reported operation is one the
 * loop's result equals; when the data cannot tell two operations apart (a
 * constant array) both are named.
 */
#ifndef PIMID_PUM_INFER_CORE_H
#define PIMID_PUM_INFER_CORE_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "pum_commands.h"

namespace pimid {
namespace infer {

struct Mix {
    uint64_t instrs = 0, nInt = 0, nMul = 0, nFp = 0, nBr = 0, nLoad = 0, nStore = 0;
};

struct Params {
    uint64_t minBytes = 1024;        /* the smallest region worth an in-array operation: one row stride */
    uint32_t maxStreams = 16;
    uint64_t idleAccesses = 32;      /* a stream not extended for this many of its PE's accesses has ended */
    uint64_t probeCap = 4ull << 20;  /* bytes of each operand the classification reads */
};

struct Stream {
    bool store = false, live = false;
    uint64_t first = 0, last = 0, next = 0;
    uint32_t elem = 0;               /* 0: one access so far */
    uint64_t count = 0;
    uint64_t ord0 = 0, ord1 = 0;     /* the PE's access ordinals of the first and the last access */
    uint64_t insn0 = 0, insn1 = 0;   /* the PE's instruction counts at the first and the last access */
    uint64_t blk = 0;                /* the block the stream began in */
    uint64_t blks[4] = {0, 0, 0, 0}; /* the blocks that have extended it: a loop's own, a few */
    uint32_t nblk = 0;
    Mix mix0, mix1;
};

struct Operand {
    uint64_t lo = 0, hi = 0;
    bool valid = false;
    uint64_t q0 = 0, q1 = 0;         /* the first and the last address the PE itself accessed: the only ones whose placement may be queried */
    uint64_t bytes() const { return hi - lo; }
};

struct Candidate {
    uint32_t pe = 0;
    uint64_t blk = 0;
    const char* cls = "";            /* init | copy | bitwise | arith */
    uint32_t op = 0;                 /* a PumOpCode; 0: a constant fill the shipped INIT0/INIT1 do not cover */
    uint32_t op2 = 0;                /* a fused pair: op (multiply by a scalar) then op2 (add or subtract) */
    unsigned width = 0;              /* element width in bits */
    bool widthAny = false;           /* the operation does not depend on the width (copy, init, bitwise) */
    bool widthAmbiguous = false;     /* a vector access: the widths 8..64 all fit the data */
    uint64_t elems = 0, bytes = 0;
    Operand dst, a, b;
    bool bScalar = false;            /* the second source is one scalar (broadcast), value imm */
    uint64_t imm = 0;                /* the scalar, or the constant of an init */
    bool swapped = false;            /* the listed operands are in the order of the stream's first accesses reversed */
    std::string also;                /* other operations the same data is consistent with */
    std::string alt;                 /* a fused pair: other readings of the same values */
    Mix mix;                         /* instruction classes over the loop's elements */
    uint64_t ord = 0;
};

struct Reject {
    std::string why;
    uint64_t n = 0;
};

/* one loop that was judged and not reported: where it ran and what its streams were */
struct RejectDetail {
    std::string why, streams;
    uint64_t blk = 0, bytes = 0;
};

inline uint64_t maskw(unsigned w) { return w >= 64 ? ~0ull : ((1ull << w) - 1); }

inline uint64_t loadw(const uint8_t* p, unsigned w) {
    switch (w) {
        case 8: return *p;
        case 16: { uint16_t v; memcpy(&v, p, 2); return v; }
        case 32: { uint32_t v; memcpy(&v, p, 4); return v; }
        default: { uint64_t v; memcpy(&v, p, 8); return v; }
    }
}

/* One element's result, exactly as the guest library's fallback loop computes it
 * (benchmarks/include/pimid_pum.h): the API's own semantics, masked to the width. */
inline uint64_t applyOp(uint32_t op, uint64_t x, uint64_t y, unsigned w) {
    uint64_t r = 0;
    switch (op) {
        case PUM_AND: r = x & y; break;
        case PUM_OR: r = x | y; break;
        case PUM_XOR: r = x ^ y; break;
        case PUM_NAND: r = ~(x & y); break;
        case PUM_NOR: r = ~(x | y); break;
        case PUM_XNOR: r = ~(x ^ y); break;
        case PUM_ADD: r = x + y; break;
        case PUM_SUB: r = x - y; break;
        case PUM_MUL: r = x * y; break;
        case PUM_CMP_EQ: r = (x == y) ? 1 : 0; break;
        case PUM_CMP_GT: r = (x > y) ? 1 : 0; break;
        case PUM_CMP_GE: r = (x >= y) ? 1 : 0; break;
        case PUM_NOT: r = ~x; break;
        case PUM_RELU: {
            const uint64_t sign = (w < 64) ? (1ull << (w - 1)) : (1ull << 63);
            r = (x & sign) ? 0 : x;
            break;
        }
        default: break;
    }
    return r & maskw(w);
}

inline bool opIsBitwise(uint32_t op) {
    return op == PUM_AND || op == PUM_OR || op == PUM_XOR || op == PUM_NAND || op == PUM_NOR || op == PUM_XNOR ||
           op == PUM_NOT;
}

class PeDetector {
  public:
    typedef std::function<bool(uint64_t addr, void* buf, size_t n)> ReadFn;

    void configure(uint32_t pe, const Params& p, ReadFn rd) { pe_ = pe; p_ = p; rd_ = std::move(rd); }
    void reset() {
        st_.clear(); done_.clear(); found_.clear(); rejects_.clear(); rejDetail_.clear();
        ord_ = insn_ = 0; mix_ = Mix(); curBlk_ = 0; accesses_ = blocks_ = clusters_ = 0;
    }

    /* the PE executed a block: its address and class counts */
    void block(uint64_t addr, uint32_t instrs, uint32_t nInt, uint32_t nMul, uint32_t nFp, uint32_t nBr,
               uint32_t nLoad, uint32_t nStore) {
        curBlk_ = addr;
        insn_ += instrs;
        mix_.instrs += instrs; mix_.nInt += nInt; mix_.nMul += nMul; mix_.nFp += nFp; mix_.nBr += nBr;
        mix_.nLoad += nLoad; mix_.nStore += nStore;
        blocks_++;
    }

    void access(bool store, uint64_t a) {
        ++ord_;
        ++accesses_;
        Stream* ext = nullptr;
        Stream* young = nullptr;
        uint64_t youngD = 0;
        for (auto& s : st_) {
            if (!s.live || s.store != store) continue;
            if (a == s.last) return;                          /* the same address again: loop-invariant, no stream */
            if (!canTake(s)) continue;                        /* another loop's code, even at the next address, is a new stream */
            if (s.elem) {
                if (a == s.next) { ext = &s; break; }
            } else if (a > s.last) {
                const uint64_t d = a - s.last;
                if (d <= 64 && (d & (d - 1)) == 0 && (!young || d < youngD)) { young = &s; youngD = d; }
            }
        }
        if (!ext && young) {   /* the second access fixes the element size, and names the block that runs the loop */
            young->elem = (uint32_t)youngD;
            if (curBlk_) young->blk = curBlk_;
            ext = young;
        }
        if (ext) {
            takeBlock(*ext);
            ext->last = a;
            ext->next = a + ext->elem;
            ext->count++;
            ext->ord1 = ord_;
            ext->insn1 = insn_;
            ext->mix1 = mix_;
        } else {
            Stream* slot = nullptr;
            for (auto& s : st_) if (!s.live) { slot = &s; break; }
            if (!slot) {
                if (st_.size() < p_.maxStreams) { st_.push_back(Stream()); slot = &st_.back(); }
                else {
                    Stream* v = nullptr;   /* the evictee: a short stream first, then the least recently extended */
                    for (auto& s : st_) {
                        if (!v) { v = &s; continue; }
                        const bool sShort = s.count < 4, vShort = v->count < 4;
                        if (sShort != vShort) { if (sShort) v = &s; }
                        else if (s.ord1 < v->ord1) v = &s;
                    }
                    finish(*v);
                    slot = v;
                }
            }
            *slot = Stream();
            slot->store = store; slot->live = true;
            slot->first = slot->last = a; slot->next = 0; slot->elem = 0; slot->count = 1;
            slot->ord0 = slot->ord1 = ord_;
            slot->insn0 = slot->insn1 = insn_;
            slot->blk = curBlk_;
            slot->blks[0] = curBlk_;
            slot->nblk = 1;
            slot->mix0 = slot->mix1 = mix_;
        }
        if ((ord_ & 15) == 0) sweep();
    }

    /* the ROI ended: every stream ends, every loop is judged */
    void flush() {
        for (auto& s : st_) if (s.live) finish(s);
        emit(true);
    }

    const std::vector<Candidate>& found() const { return found_; }
    const std::vector<RejectDetail>& rejectDetail() const { return rejDetail_; }
    std::vector<Reject> rejects() const {
        std::vector<Reject> r;
        for (const auto& kv : rejects_) r.push_back(Reject{kv.first, kv.second});
        return r;
    }
    uint64_t accesses() const { return accesses_; }
    uint64_t blocks() const { return blocks_; }
    uint64_t clusters() const { return clusters_; }

  private:
    uint32_t pe_ = 0;
    Params p_;
    ReadFn rd_;
    std::vector<Stream> st_, done_;
    std::vector<Candidate> found_;
    std::map<std::string, uint64_t> rejects_;
    std::vector<RejectDetail> rejDetail_;
    const std::vector<Stream>* cur_ = nullptr;   /* the loop being judged */
    std::vector<uint8_t> dpre_, dpost_, apre_, apost_;   /* the bytes around the destination and the first source */
    bool rim_ = false;
    static const int kRim = 256;
    uint64_t ord_ = 0, insn_ = 0, curBlk_ = 0;
    uint64_t accesses_ = 0, blocks_ = 0, clusters_ = 0;
    Mix mix_;

    /* a stream is one loop's: the block that runs the access must be one of the few that have extended it, and a new
     * block joins only while the stream is young (an unrolled or branching loop body is a few blocks) */
    bool canTake(const Stream& s) const {
        for (uint32_t i = 0; i < s.nblk; i++) if (s.blks[i] == curBlk_) return true;
        return s.count < 16 && s.nblk < 4;
    }
    void takeBlock(Stream& s) {
        for (uint32_t i = 0; i < s.nblk; i++) if (s.blks[i] == curBlk_) return;
        if (s.nblk < 4) s.blks[s.nblk++] = curBlk_;
    }

    uint64_t minElems(uint32_t elem) const {
        return elem ? std::max<uint64_t>(16, p_.minBytes / elem) : ~0ull;
    }
    void finish(Stream& s) {
        if (!s.live) return;
        s.live = false;
        if (s.elem && s.count >= minElems(s.elem)) done_.push_back(s);
    }
    void sweep() {
        for (auto& s : st_)
            if (s.live && ord_ - s.ord1 > p_.idleAccesses) finish(s);
        emit(false);
    }
    void rej(const char* why) {
        rejects_[why]++;
        if (!cur_ || rejDetail_.size() >= 16) return;
        RejectDetail d;
        d.why = why;
        uint64_t big = 0;
        char b[96];
        for (const auto& s : *cur_) {
            snprintf(b, sizeof b, "%s%s 0x%llx n=%llu e=%u", d.streams.empty() ? "" : "; ", s.store ? "store" : "load",
                     (unsigned long long)s.first, (unsigned long long)s.count, s.elem);
            d.streams += b;
            if (s.count * s.elem > big) { big = s.count * s.elem; d.blk = s.blk; }
        }
        d.bytes = big;
        rejDetail_.push_back(d);
    }

    /* judge every group of finished streams whose time spans overlap, unless a live stream could still join it */
    void emit(bool force) {
        if (done_.empty()) return;
        std::sort(done_.begin(), done_.end(), [](const Stream& x, const Stream& y) { return x.insn0 < y.insn0; });
        std::vector<Stream> keep;
        size_t i = 0;
        while (i < done_.size()) {
            size_t j = i;
            uint64_t end = done_[i].insn1;
            while (j + 1 < done_.size() && done_[j + 1].insn0 <= end) { ++j; end = std::max(end, done_[j].insn1); }
            bool wait = false;
            if (!force)
                for (const auto& s : st_) if (s.live && s.count >= 8 && s.insn0 <= end) wait = true;
            if (wait) {
                for (size_t k = i; k <= j; k++) keep.push_back(done_[k]);
            } else {
                std::vector<Stream> cl(done_.begin() + i, done_.begin() + j + 1);
                clusters_++;
                judge(cl);
            }
            i = j + 1;
        }
        done_.swap(keep);
    }

    static bool overlaps(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) { return a0 < b1 && b0 < a1; }

    struct Hit {
        uint32_t op = 0, op2 = 0;
        unsigned width = 0;
        bool swapped = false, bScalar = false;
        uint64_t imm = 0;
    };

    void judge(std::vector<Stream>& cl) {
        cur_ = &cl;
        judge1(cl);
        cur_ = nullptr;
    }

    void judge1(std::vector<Stream>& cl) {
        const Stream* D = nullptr;
        int nst = 0;
        for (const auto& s : cl) if (s.store) { nst++; if (!D || s.count > D->count) D = &s; }
        if (!nst) { rej("loads only (a scan or a reduction)"); return; }
        if (nst > 1) { rej("several store streams"); return; }
        const uint64_t tol = std::max<uint64_t>(2, D->count / 64);
        std::vector<const Stream*> L;
        for (const auto& s : cl) {
            if (s.store) continue;
            const bool sameN = s.count + tol >= D->count && D->count + tol >= s.count;
            if (!sameN || s.elem != D->elem) { rej("a load stream of another length or element size"); return; }
            L.push_back(&s);
        }
        if (L.size() > 2) { rej("more than two load streams"); return; }
        std::sort(L.begin(), L.end(), [](const Stream* x, const Stream* y) { return x->ord0 < y->ord0; });
        const uint32_t elem = D->elem;
        const uint64_t dEnd = D->last + elem;
        for (const Stream* s : L) {
            if (overlaps(s->first, s->last + elem, D->first, dEnd)) {
                rej(s->first == D->first ? "in place: the source is overwritten, its values are gone"
                                         : "operands overlap");
                return;
            }
        }
        const uint64_t nElem = std::min<uint64_t>(D->count, p_.probeCap / elem);
        const size_t nb = (size_t)(nElem * elem);
        std::vector<uint8_t> dv(nb), av, bv;
        if (!rd_ || !rd_(D->first, dv.data(), nb)) { rej("the destination could not be read"); return; }
        if (L.size() >= 1) {
            av.resize(nb);
            if (!rd_(L[0]->first, av.data(), nb)) { rej("a source could not be read"); return; }
        }
        if (L.size() == 2) {
            bv.resize(nb);
            if (!rd_(L[1]->first, bv.data(), nb)) { rej("a source could not be read"); return; }
        }
        /* a library copy or fill runs its loop on whole lines or vectors and handles the head and the tail apart: the bytes
         * around the streams tell where the region really begins and ends */
        rim_ = false;
        if (elem >= 16 && L.size() <= 1 && D->first >= kRim && (L.empty() || L[0]->first >= kRim)) {
            dpre_.assign(kRim, 0); dpost_.assign(kRim, 0); apre_.assign(kRim, 0); apost_.assign(kRim, 0);
            rim_ = rd_(D->first - kRim, dpre_.data(), kRim) && rd_(dEnd, dpost_.data(), kRim);
            if (rim_ && L.size() == 1)
                rim_ = rd_(L[0]->first - kRim, apre_.data(), kRim) && rd_(L[0]->last + elem, apost_.data(), kRim);
        }
        Candidate c;
        c.pe = pe_;
        c.blk = D->blk;
        c.ord = D->ord0;
        c.elems = D->count;
        c.bytes = dEnd - D->first;
        c.dst = Operand{D->first, dEnd, true};
        c.dst.q0 = D->first; c.dst.q1 = D->last;
        if (L.size() >= 1) { c.a = Operand{L[0]->first, L[0]->last + elem, true}; c.a.q0 = L[0]->first; c.a.q1 = L[0]->last; }
        if (L.size() == 2) { c.b = Operand{L[1]->first, L[1]->last + elem, true}; c.b.q0 = L[1]->first; c.b.q1 = L[1]->last; }
        if (D->count > 1) {
            const uint64_t n1 = D->count - 1;
            c.mix.instrs = (D->mix1.instrs - D->mix0.instrs) / n1;
            c.mix.nInt = (D->mix1.nInt - D->mix0.nInt) / n1;
            c.mix.nMul = (D->mix1.nMul - D->mix0.nMul) / n1;
            c.mix.nFp = (D->mix1.nFp - D->mix0.nFp) / n1;
            c.mix.nBr = (D->mix1.nBr - D->mix0.nBr) / n1;
            c.mix.nLoad = (D->mix1.nLoad - D->mix0.nLoad) / n1;
            c.mix.nStore = (D->mix1.nStore - D->mix0.nStore) / n1;
        }
        const bool fp = (D->mix1.nFp - D->mix0.nFp) > 0;
        bool ok = false;
        if (L.empty()) ok = classifyInit(c, dv, elem);
        else if (L.size() == 1) ok = classifyUnary(c, dv, av, elem, fp);
        else ok = classifyBinary(c, dv, av, bv, elem, fp);
        if (ok) found_.push_back(c);
    }

    static std::vector<unsigned> widthsFor(uint32_t elem) {
        if (elem == 1 || elem == 2 || elem == 4 || elem == 8) return std::vector<unsigned>{elem * 8u};
        return std::vector<unsigned>{8u, 16u, 32u, 64u};
    }

    int dstAt(const std::vector<uint8_t>& dv, int64_t p) const {
        const int64_t nb = (int64_t)dv.size();
        if (p >= 0 && p < nb) return dv[(size_t)p];
        if (rim_ && p < 0 && p >= -kRim) return dpre_[(size_t)(kRim + p)];
        if (rim_ && p >= nb && p < nb + kRim) return dpost_[(size_t)(p - nb)];
        return -1;
    }
    int srcAt(const std::vector<uint8_t>& av, int64_t p) const {
        const int64_t nb = (int64_t)av.size();
        if (p >= 0 && p < nb) return av[(size_t)p];
        if (rim_ && p < 0 && p >= -kRim) return apre_[(size_t)(kRim + p)];
        if (rim_ && p >= nb && p < nb + kRim) return apost_[(size_t)(p - nb)];
        return -1;
    }

    bool classifyInit(Candidate& c, const std::vector<uint8_t>& dv, uint32_t elem) {
        const int64_t nb = (int64_t)dv.size(), m = 128;
        c.widthAny = true;
        c.width = elem <= 8 ? elem * 8 : 8;
        if (elem >= 16 && nb >= 4 * m) {
            /* a vector fill: the interior is the constant, the edges are scanned for where it ends */
            bool same = true;
            for (int64_t i = m + 1; i < nb - m && same; i++) same = dv[(size_t)i] == dv[(size_t)m];
            if (same) {
                const int b = dv[(size_t)m];
                int64_t lo = m, hi = nb - m;   /* trim what the stream overshoots; the head and the tail a library stores apart stay out */
                while (lo > 0 && dv[(size_t)(lo - 1)] == b) lo--;
                while (hi < nb && dv[(size_t)hi] == b) hi++;
                c.cls = "init";
                c.imm = (uint64_t)b;
                c.op = b == 0 ? (uint32_t)PUM_INIT0 : (b == 0xff ? (uint32_t)PUM_INIT1 : 0u);
                c.dst.lo += (uint64_t)lo; c.dst.hi = c.dst.lo + (uint64_t)(hi - lo);
                c.bytes = (uint64_t)(hi - lo);
                c.elems = c.bytes / elem;
                return true;
            }
        }
        bool same = true;
        for (size_t i = 1; i < dv.size() && same; i++) same = dv[i] == dv[0];
        if (same) {
            c.cls = "init";
            c.imm = dv[0];
            c.op = dv[0] == 0 ? (uint32_t)PUM_INIT0 : (dv[0] == 0xff ? (uint32_t)PUM_INIT1 : 0u);
            return true;
        }
        if (elem == 2 || elem == 4 || elem == 8) {
            bool per = true;
            for (size_t i = elem; i < dv.size() && per; i += elem) per = memcmp(&dv[i], &dv[0], elem) == 0;
            if (per) {
                c.cls = "init";
                c.op = 0;
                c.imm = loadw(dv.data(), elem * 8);
                c.widthAny = false;
                return true;
            }
        }
        rej("stores of varying values (not a constant fill)");
        return false;
    }

    bool classifyUnary(Candidate& c, const std::vector<uint8_t>& dv, const std::vector<uint8_t>& av, uint32_t elem,
                       bool fp) {
        const bool vec = elem >= 16 && (int64_t)dv.size() >= 1024;
        if (!vec && memcmp(dv.data(), av.data(), dv.size()) == 0) {
            c.cls = "copy"; c.op = PUM_COPY; c.widthAny = true; c.width = elem <= 8 ? elem * 8 : 8;
            return true;
        }
        if (vec) {
            /* a library copy of whole lines or vectors: the streams' first addresses need not correspond byte for byte,
             * so the source is tried at small shifts, and the edges of the matching run are scanned */
            const int64_t nb = (int64_t)dv.size(), m = 256;
            for (int64_t k = 0; k <= 2 * m; k++) {
                const int64_t d = (k & 1) ? (k + 1) / 2 : -(k / 2);
                if (memcmp(&dv[(size_t)m], &av[(size_t)(m + d)], (size_t)(nb - 2 * m)) != 0) continue;
                /* the matching run: trimmed where the stream overshoots, and extended into the head and the tail a library
                 * copies apart (at most 128 bytes, and only over bytes that are equal and not zero, which prove the copy) */
                auto eq = [&](int64_t p, bool nonzero) {
                    const int x = dstAt(dv, p), y = srcAt(av, p + d);
                    return x >= 0 && y >= 0 && x == y && (!nonzero || x != 0);
                };
                int64_t lo = m, hi = nb - m;
                while (lo > 0 && eq(lo - 1, false)) lo--;
                if (lo == 0) while (lo > -128 && eq(lo - 1, true)) lo--;
                while (hi < nb && eq(hi, false)) hi++;
                if (hi == nb) while (hi < nb + 128 && eq(hi, true)) hi++;
                c.cls = "copy"; c.op = PUM_COPY; c.widthAny = true; c.width = 8;
                const uint64_t df = c.dst.lo, af = c.a.lo;
                c.dst.lo = df + (uint64_t)lo; c.dst.hi = c.dst.lo + (uint64_t)(hi - lo);
                c.a.lo = (uint64_t)((int64_t)af + lo + d); c.a.hi = c.a.lo + (uint64_t)(hi - lo);
                c.bytes = (uint64_t)(hi - lo);
                c.elems = c.bytes / elem;
                return true;
            }
        }
        for (unsigned w : widthsFor(elem)) {
            const size_t eb = w / 8, ne = dv.size() / eb;
            if (!ne) continue;
            std::string hits;
            Hit h;
            auto unary = [&](uint32_t op) -> bool {
                for (size_t i = 0; i < ne; i++)
                    if (applyOp(op, loadw(&av[i * eb], w), 0, w) != loadw(&dv[i * eb], w)) return false;
                return true;
            };
            if (unary(PUM_NOT)) h.op = PUM_NOT;
            if (unary(PUM_RELU)) {
                if (!h.op) h.op = PUM_RELU;
                else hits += std::string(pumOpName(PUM_RELU)) + " ";
            }
            if (!h.op) {
                /* one scalar operand: the scalar is solved from the first elements, then every element is checked */
                static const uint32_t sops[] = {PUM_ADD, PUM_SUB, PUM_XOR, PUM_MUL, PUM_AND, PUM_OR};
                for (uint32_t op : sops) {
                    bool found = false;
                    uint64_t kk = 0;
                    for (size_t t = 0; t < std::min<size_t>(ne, 8) && !found; t++) {
                        const uint64_t x = loadw(&av[t * eb], w), d = loadw(&dv[t * eb], w), m = maskw(w);
                        uint64_t k = 0;
                        bool have = true;
                        switch (op) {
                            case PUM_ADD: k = (d - x) & m; break;
                            case PUM_SUB: k = (x - d) & m; break;
                            case PUM_XOR: k = (d ^ x) & m; break;
                            case PUM_MUL:   /* x * k = d mod 2^w: solved for an odd x with its inverse */
                                if (x & 1) { uint64_t inv = x; for (int r = 0; r < 6; r++) inv *= 2 - x * inv; k = (d * inv) & m; }
                                else have = false;
                                break;
                            case PUM_AND: if ((d & ~x & m) == 0) k = d; else have = false; break;
                            default: if ((x & ~d & m) == 0) k = d; else have = false; break;
                        }
                        if (!have) continue;
                        bool all = true;
                        for (size_t i = 0; i < ne && all; i++)
                            all = applyOp(op, loadw(&av[i * eb], w), k, w) == loadw(&dv[i * eb], w);
                        if (all) { found = true; kk = k; }
                    }
                    if (!found) continue;
                    const uint64_t m = maskw(w);
                    const bool degenerate = ((op == PUM_ADD || op == PUM_SUB || op == PUM_XOR || op == PUM_OR) && kk == 0) ||
                                            (op == PUM_MUL && kk == 1) || (op == PUM_AND && kk == m);
                    if (degenerate) continue;
                    if (!h.op) { h.op = op; h.bScalar = true; h.imm = kk; }
                    else hits += std::string(pumOpName(op)) + " ";
                }
            }
            if (!h.op) continue;
            c.op = h.op;
            c.bScalar = h.bScalar; c.imm = h.imm;
            c.cls = opIsBitwise(h.op) ? "bitwise" : "arith";
            c.width = w;
            c.widthAny = opIsBitwise(h.op);
            c.widthAmbiguous = !(elem == 1 || elem == 2 || elem == 4 || elem == 8) && !c.widthAny;
            c.also = hits;
            return true;
        }
        rej(fp ? "floating-point loop: the shipped operations are integer" : "one source: no shipped operation reproduces the stores");
        return false;
    }

    bool classifyBinary(Candidate& c, const std::vector<uint8_t>& dv, const std::vector<uint8_t>& av,
                        const std::vector<uint8_t>& bv, uint32_t elem, bool fp) {
        static const uint32_t ops[] = {PUM_ADD, PUM_SUB, PUM_AND, PUM_OR, PUM_XOR, PUM_MUL, PUM_NAND, PUM_NOR,
                                       PUM_XNOR, PUM_CMP_EQ, PUM_CMP_GT, PUM_CMP_GE};
        for (unsigned w : widthsFor(elem)) {
            const size_t eb = w / 8, ne = dv.size() / eb;
            if (!ne) continue;
            Hit h;
            std::string hits, fusedText;
            c.alt.clear();
            auto test = [&](uint32_t op, bool swap) -> bool {
                const std::vector<uint8_t>& X = swap ? bv : av;
                const std::vector<uint8_t>& Y = swap ? av : bv;
                for (size_t i = 0; i < ne; i++)
                    if (applyOp(op, loadw(&X[i * eb], w), loadw(&Y[i * eb], w), w) != loadw(&dv[i * eb], w)) return false;
                return true;
            };
            for (uint32_t op : ops) {
                const bool order = test(op, false);
                const bool noncomm = (op == PUM_SUB || op == PUM_CMP_GT || op == PUM_CMP_GE);
                const bool swap = noncomm && test(op, true);
                if (!order && !swap) continue;
                if (!h.op) { h.op = op; h.swapped = !order; }
                else hits += std::string(pumOpName(op)) + " ";
            }
            if (!h.op) {
                /* d = a +/- k*b (or b +/- k*a) for a small scalar k: a scaled operand then an add, two API calls */
                for (int swap = 0; swap < 2; swap++) {
                    const std::vector<uint8_t>& X = swap ? bv : av;   /* the plain operand */
                    const std::vector<uint8_t>& Y = swap ? av : bv;   /* the scaled one */
                    for (uint64_t k = 2; k <= 64; k++) {
                        for (int sub = 0; sub < 2; sub++) {
                            bool all = true;
                            for (size_t i = 0; i < ne && all; i++) {
                                const uint64_t x = loadw(&X[i * eb], w), y = loadw(&Y[i * eb], w);
                                const uint64_t r = sub ? (x - k * y) : (x + k * y);
                                all = (r & maskw(w)) == loadw(&dv[i * eb], w);
                            }
                            if (!all) continue;
                            /* the data can fit several readings (constant arrays): the smallest scalar is the plain one */
                            char alt[96];
                            snprintf(alt, sizeof alt, "%s %s %llu * %s", swap ? "the second-loaded array" : "the first-loaded array", sub ? "-" : "+",
                                     (unsigned long long)k, swap ? "the first" : "the second");
                            if (!h.op || k < h.imm) {
                                if (h.op) { if (!c.alt.empty()) c.alt += "; "; c.alt += fusedText; }
                                h.op = PUM_MUL; h.op2 = sub ? PUM_SUB : PUM_ADD; h.swapped = swap != 0; h.bScalar = true; h.imm = k;
                                fusedText = alt;
                            } else if (c.alt.size() < 160) {
                                if (!c.alt.empty()) c.alt += "; ";
                                c.alt += alt;
                            }
                        }
                    }
                }
            }
            if (!h.op) continue;
            c.op = h.op; c.op2 = h.op2;
            c.swapped = h.swapped; c.bScalar = false; c.imm = h.imm;
            if (h.op2) {   /* the scaled stream is the second source in the report, the plain one the first */
                if (h.swapped) std::swap(c.a, c.b);
                c.swapped = false;
                c.bScalar = false;
            } else if (h.swapped) {
                std::swap(c.a, c.b);
            }
            c.cls = h.op2 ? "arith" : (opIsBitwise(h.op) ? "bitwise" : "arith");
            c.width = w;
            c.widthAny = !h.op2 && opIsBitwise(h.op);
            c.widthAmbiguous = !(elem == 1 || elem == 2 || elem == 4 || elem == 8) && !c.widthAny;
            c.also = hits;
            return true;
        }
        rej(fp ? "floating-point loop: the shipped operations are integer" : "two sources: no shipped operation reproduces the stores");
        return false;
    }
};

}  // namespace infer
}  // namespace pimid

#endif  // PIMID_PUM_INFER_CORE_H
