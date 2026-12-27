#ifndef BANK_TABLE_H_
#define BANK_TABLE_H_
/* (1.14.38) The banks of one SRAM/NVM memory controller and its write buffer, booked in the order of arrival. A bank serves one request at a time and
 * does not interrupt it. Held requests (reads, and writes the controller does not post) go in the order of arrival, ahead of the posted writes
 * that wait; while more than 80 % of the buffer's entries are taken its oldest writes keep their place, until at most 80 % would remain. Nothing
 * that arrives later goes ahead of a held request, so its start is known when it is booked. PEMemoryInterface keeps the same table for an
 * element's own requests; fed with the requests of all elements in the order of arrival (GarnetNetwork's closed-loop replay) it is exact for
 * a bank they share. */
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>
class BankTable {
  public:
    explicit BankTable(size_t entries) : D_(entries) {}
    /* a request reaches `bank` at `at` and keeps it busy for `occ`: the time its service starts */
    double book(uint32_t bank, double at, double occ, bool post) {
        Bank& b = banks_[bank];
        if (D_) commit_(b, at);
        const double from = (D_ && !post) ? b.fixedEnd : b.free, start = from > at ? from : at;
        if (!D_) b.free = start + occ;
        else if (post) {
            b.free = start + occ; last_ = next_++;
            buf_.emplace(last_, Entry{bank, start, start + occ, start + occ, false}); done_.emplace(start + occ, last_); b.q.push_back(last_);
        } else {
            double prev = start + occ; b.fixedEnd = prev;
            for (uint64_t id : b.q) {
                auto it = buf_.find(id); if (it == buf_.end()) continue;
                Entry& e = it->second;
                if (e.start < prev) { const double d = prev - e.start; e.start += d; e.end += d; setDone_(id, e, e.done + d); }
                prev = e.end;
            }
            b.free = prev;
        }
        return start;
    }
    /* the write booked last was issued at `issue` and its acknowledgement, if it blocked, would be back at `done`: the time the buffer takes it */
    double take(double issue, double done) {
        auto me = buf_.find(last_); const uint64_t id = last_; last_ = ~0ull;
        if (me == buf_.end()) return issue;
        free_(issue);
        double at = issue; const size_t n = buf_.size(), high = D_ * 4 / 5;
        if (n > D_) { size_t k = n - D_; for (const auto& c : done_) { if (c.second == id) continue; if (--k == 0) { if (c.first > issue) at = c.first; break; } } }
        me = buf_.find(id); if (me == buf_.end()) return at;
        setDone_(id, me->second, done < at ? at : done);
        if (n > high) {
            size_t kept = 0; for (const auto& kv : buf_) if (kv.second.fixed || kv.second.start <= issue) kept++;
            for (auto it = buf_.begin(); it != buf_.end() && kept < n - high; ++it) {
                Entry& e = it->second; if (e.fixed || e.start <= issue) continue;
                Bank& b = banks_[e.bank]; commit_(b, issue);
                for (auto q = b.q.begin(); q != b.q.end(); ++q) if (*q == it->first) { b.q.erase(q); break; }
                e.fixed = true; if (e.end > b.fixedEnd) b.fixedEnd = e.end; kept++;
            }
        }
        return at;
    }
  private:
    struct Entry { uint32_t bank; double start, end, done; bool fixed; };
    struct Bank { double free = 0.0, fixedEnd = 0.0; std::deque<uint64_t> q; };   // free: after all its work; fixedEnd: after what keeps its place; q: the writes that wait
    size_t D_; uint64_t next_ = 0, last_ = ~0ull;
    std::map<uint64_t, Entry> buf_; std::set<std::pair<double, uint64_t>> done_; std::unordered_map<uint32_t, Bank> banks_;
    void setDone_(uint64_t id, Entry& e, double d) { done_.erase(std::make_pair(e.done, id)); e.done = d; done_.insert(std::make_pair(d, id)); }
    void commit_(Bank& b, double t) {   // the waiting writes that have started by t
        while (!b.q.empty()) {
            auto it = buf_.find(b.q.front());
            if (it != buf_.end()) { if (it->second.start > t) break; it->second.fixed = true; if (it->second.end > b.fixedEnd) b.fixedEnd = it->second.end; }
            b.q.pop_front();
        }
    }
    void free_(double t) {   // the writes acknowledged by t leave the buffer
        while (!done_.empty() && done_.begin()->first <= t) {
            auto it = buf_.find(done_.begin()->second);
            if (it != buf_.end()) { if (!it->second.fixed) commit_(banks_[it->second.bank], it->second.start); buf_.erase(it); }
            done_.erase(done_.begin());
        }
    }
};
#endif
