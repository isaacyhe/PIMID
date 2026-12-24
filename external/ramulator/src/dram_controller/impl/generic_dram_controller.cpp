#include <deque>
#include <functional>
#include <map>
#include <iostream>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <queue>
#include <iterator>
#include <tuple>
#include <algorithm>
#include <sstream>   // (1.14.22): the replay's column command list
#include "dram_controller/controller.h"
#include "memory_system/memory_system.h"

namespace Ramulator {

class GenericDRAMController final : public IDRAMController, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IDRAMController, GenericDRAMController, "Generic", "A generic DRAM controller.");
  private:
    std::deque<Request> pending;          // A queue for read requests that are about to finish (callback after RL)

    ReqBuffer m_active_buffer;            // Buffer for requests being served. This has the highest priority 
    ReqBuffer m_priority_buffer;          // Buffer for high-priority requests (e.g., maintenance like refresh).
    ReqBuffer m_read_buffer;              // Read request buffer
    ReqBuffer m_write_buffer;             // Write request buffer

    int m_bank_addr_idx = -1;

    float m_wr_low_watermark;
    float m_wr_high_watermark;
    bool m_ref_holds_rank = false;   // PIMID (1.14.27)
    bool  m_is_write_mode = false;

    /* PIMID 1.12.17: bank-parallel mode for processing elements placed below the
     * channel tier. Each element drives its own bank, so there is no shared
     * command bus (one command per BANK per cycle, not per channel) and no shared
     * data bus of their own (reads and writes both served; a HOST request still obeys the DIMM data bus, see m_pimid_hdb). The DRAM's
     * remaining timing constraints decide readiness, re-evaluated after every
     * command issued in the cycle, so activation limits (tRRD, tFAW) still hold
     * across banks. Off by default: the shipped behaviour is unchanged. */
    bool m_pimid_bank_parallel = false;
    int  m_pimid_banks_per_channel = 1;
    /* PIMID 1.12.18: per-chip bank state for PE traffic at chip-level placement.
     * Each x8 chip is its own Ramulator rank; a host request (source_id 1 in the ROI, 3 outside) drives every chip of
     * its rank in lock step (see m_pimid_ls; (1.12.151): one queue entry, before that one request per chip with the
     * copies past chip 0 sent as source_id 4/6 "shadows"); its chip ACTs past chip 0 are host chip ACTs (energy).
     * The DIMM command/address bus binds HOST commands only (PE commands are issued by each chip's in-chip
     * controller): a host command occupies the channel's CA bus for its command cycles (the channel-level
     * ACT-following constraint of the unfiltered timing table: DDR5 two-cycle ACT/RD/WR = 2, else 1), once for all
     * the chips it is broadcast to. Off unless the replay sets pimid_host_ca_bus. */
    bool m_pimid_host_ca = false;
    std::vector<int> m_pimid_ca_occ;
    long m_pimid_ca_free = 0;
    uint64_t s_pimid_shadow_acts = 0, s_pimid_ca_waits = 0;
    /* PIMID (1.12.169): the HOST DATA BUS at bank-parallel placements. Bank-parallel mode removes every column-to-column
     * constraint above the PE tier because a PE's data stays inside its chip; a HOST column command (RD/WR/RDA/WRA
     * of source_id 1/3) crosses the DIMM's DQ bus, which carries one burst at a time: BL/2 clocks (nBL: BL16 = 8 tCK,
     * JEDEC JESD79-5, burst length and the CAS timing parameters) per column access of a channel (a DDR5 sub-channel),
     * in either direction. A host column command therefore cannot issue before the previous host burst of its channel
     * has left the bus; the chips of a lock-step rank share it (one burst per host request). A PE command neither
     * waits for the bus nor occupies it. Off unless the replay sets pimid_host_data_bus. */
    bool m_pimid_hdb = false;
    int  m_hdb_burst = 0;                  // clocks one burst holds the bus
    std::vector<char> m_hdb_col;           // by command: a column command
    /* (1.14.22): one bus per node of the level that holds the data-bus rule (m_hdb_buslv: the channel, or an HBM
     * pseudo-channel, whose bus is its own), the first clock each takes the next host burst. Before, one free clock for the
     * controller: two pseudo-channels of one channel shared it. */
    std::vector<Clk_t> m_hdb_freeu;
    int m_hdb_buslv = 0;
    std::string m_hdb_burst_name = "nBL";   // (1.14.22): the part record's network.burst_timing (LPDDR5 nBL16)
    std::string m_hdb_cmds_csv = "RD,WR,RDA,WRA";   // (1.14.22): the part record's column commands (bank_parallel.column_commands)
    uint64_t s_hdb_cmds = 0;
    /* PIMID (1.12.173): the rest of the host column-to-column spacing of the standard (JEDEC JESD79-5, the timing table
     * captured before the replay filters it): same-bank-group column spacing, the read/write and write/read turnaround
     * and the rank-to-rank switch. Kept between HOST column commands only. The chips of a lock-step rank are one rank
     * on the bus (the rank level counts DIMM ranks). */
    struct HdbCons { int lvl; int prev; int val; bool sib; };
    std::vector<std::vector<HdbCons>> m_hdb_cons;                 // by the following command
    std::vector<int> m_hdb_radix;                                 // node count per level
    std::vector<std::vector<std::vector<Clk_t>>> m_hdb_last;      // [level][command][node]: last host issue clock
    int m_hdb_top = -1;
    /* PIMID (1.14.22): the column-command spacing probe, for the physical-bound check of the PE traffic. Per bank and per rank
     * (a DDR chip): the commands, the smallest gap between two consecutive column commands, and the smallest span of 16
     * consecutive ones (the sustained peak). The probe reads and writes nothing the timing reads. */
    struct CpUnit { Clk_t last = -1, gap = INT64_MAX, span = INT64_MAX; uint64_t n = 0; Clk_t ring[16] = {}; };
    bool m_pimid_colprobe = false;
    int m_cp_rank_lv = 0;
    std::vector<char> m_cp_col;
    std::vector<int> m_cp_radix;
    std::vector<CpUnit> m_cp_bank, m_cp_rank;
    static void cp_hit(CpUnit& u, Clk_t now) {
      if (u.last >= 0 && now - u.last < u.gap) u.gap = now - u.last;
      u.ring[u.n & 15] = now;
      if (u.n >= 15) { const Clk_t sp = now - u.ring[(u.n + 1) & 15]; if (sp < u.span) u.span = sp; }   // the oldest of the 16 held
      u.n++; u.last = now;
    }
    void cp_note(const Request& r, int cmd) {
      if (!m_pimid_colprobe || (r.source_id == 1 || r.source_id == 3 || r.source_id == 8) || cmd < 0 || cmd >= (int)m_cp_col.size() || !m_cp_col[cmd]) return;
      size_t f = 0, fr = 0;
      for (int l = 0; l <= (int)m_cp_radix.size() - 1; l++) {
        if (r.addr_vec[l] < 0) return;
        f = f * (size_t)m_cp_radix[l] + (size_t)r.addr_vec[l];
        if (l == m_cp_rank_lv) fr = f;
      }
      if (f < m_cp_bank.size()) cp_hit(m_cp_bank[f], m_clk);
      if (fr < m_cp_rank.size()) cp_hit(m_cp_rank[fr], m_clk);
    }
    int hdb_node(int l, const AddrVec_t& a) const {
      int id = 0;
      for (int k = 1; k <= l; k++) {
        int v = a[k];
        if (v < 0) return -1;
        if (k == m_pimid_rank_lv && m_pimid_ls > 1) v /= m_pimid_ls;
        id = id * m_hdb_radix[k] + v;
      }
      return id;
    }
    /* PIMID (1.12.173): host write drain. The host's reads and writes are batched like a controller's: write mode is entered
     * when the host writes held exceed the high mark of the per-channel queue (a 48-entry queue: the published controller the marks come from)
     * or no host read is held, and left when they fall below the low mark while a host read is held (or none is left).
     * The bank-parallel queue is scaled by the bank count for the PEs, so its marks would never be reached by the host. */
    static constexpr int m_hdb_wq = 48;   // the per-channel write queue of the published controller (Chatterjee et al., HPCA 2012); marks 32/16
    bool m_hdb_wm = false;
    int m_hdb_hc[3][2] = {{0, 0}, {0, 0}, {0, 0}};                // host requests held: [read, write, active buffer][read, write]
    int m_hdb_drain_writes = 0;    // (1.14.26): pimid_host_drain_writes (0 = no limit)
    int m_hdb_drain_reads = 0;     // (1.14.26): pimid_host_drain_reads (0 = no limit)
    int m_hdb_wq_limit = 0;        // (1.14.26): pimid_host_write_queue (0 = share m_write_buffer)
    int m_hdb_bypass_limit = -1;   // (1.14.26): pimid_host_bypass_limit (-1 = none)
    int m_hdb_turn_rd = 0, m_hdb_turn_wr = 0;   // (1.14.26): host column cmds since last m_hdb_wm flip
    uint64_t s_pimid_pe_rd_refused = 0, s_pimid_pe_wr_refused = 0, s_pimid_host_wr_refused_q = 0;
    uint64_t s_hdb_rd_turns = 0, s_hdb_rd_turn_cmds = 0, s_hdb_wr_turns = 0, s_hdb_wr_turn_cmds = 0;
    uint64_t s_pimid_bp_holds = 0, s_pimid_bp_lapses = 0;
    uint64_t s_pimid_host_rd_max_wait = 0, s_pimid_host_wr_max_wait = 0, s_pimid_host_rd_max_at = 0;   // the last: the clock the longest read wait ended
    bool m_hdb_bp_on = false, m_bp_warned = false;
    int m_bp_groups = 0;
    std::vector<std::array<int, 3>> m_bp_wait;   // (1.14.26): [group][read, write, active] host requests held
    std::vector<int> m_bp_counts;                // (1.14.26): [group * m_pimid_ls + chip] PE column cmds while host waits
    std::vector<int> m_bp_max;                   // (1.14.26): [group] max across chips
    std::vector<Clk_t> m_bp_hold_since;          // (1.14.26): [group] first clock in HOLD (-1 = not held)
    static bool pimid_is_host(const Request& r) { return r.source_id == 1 || r.source_id == 3; }
    /* PIMID (1.14.27): a RELAY in the buffer chip of each rank (pim.relay) reads and writes the banks of its rank over the rank's own
     * data wires, chips to buffer chip. Its requests carry source_id 8 and drive one bank of every chip in lock step, as a host request
     * does. On those wires host and relay bursts keep the standard's same-rank column spacing and turnaround (the rules captured for the
     * host data bus at the rank and below); the channel's bus and the rank-to-rank gap bind host bursts only, so the relays of one
     * channel work side by side. Host first: a relay request that has not opened its row, and every further burst of its row, waits
     * while a host request of its rank waits for service. Bursts without a bank (rl_state: the controllers' state registers) take the
     * wires only. */
    bool m_rl_on = false;
    const char* m_rl_dbg = std::getenv("PIMID_RELAY_DEBUG");
    std::vector<std::vector<std::vector<Clk_t>>> m_rl_last;   // as m_hdb_last, of the relay's column commands
    std::vector<std::array<int, 3>> m_rl_hw;                  // by rank: host requests held [read, write, active]
    std::vector<std::array<int, 3>> m_rl_hb;                  // by bank of a rank: the same
    struct RlState { int left = 0; std::function<void()> cb; };
    std::vector<std::deque<RlState>> m_rl_st;                 // by rank
    size_t m_rl_stn = 0;
    int m_rl_rd = -1;
    uint64_t s_rl_rd = 0, s_rl_wr = 0, s_rl_acts = 0, s_rl_state = 0, s_rl_yields = 0;
    static bool pimid_is_relay(const Request& r) { return r.source_id == 8; }
    int rl_rank(const AddrVec_t& a) const { return hdb_node(m_pimid_rank_lv, a); }
    bool rl_host_waits(int k) const { return m_rl_hw[k][2] > 0 || m_rl_hw[k][m_hdb_wm ? 1 : 0] > 0; }
    bool rl_blocked(const Request& r) {
      if (!m_rl_on || !pimid_is_relay(r)) return false;
      const int k = rl_rank(r.addr_vec);
      if (k < 0 || !rl_host_waits(k)) return false;
      if (r.command == r.final_command) {   // its row is open: a host request that needs this bank cannot have it before the transfer has gone, so the transfer goes on
        const int g = hdb_node(m_bank_addr_idx, r.addr_vec);
        if (g >= 0 && g < (int)m_rl_hb.size() && (m_rl_hb[g][2] > 0 || m_rl_hb[g][m_hdb_wm ? 1 : 0] > 0)) return false;
      }
      s_rl_yields++;
      return true;
    }
    Clk_t rl_ready_at(const AddrVec_t& a, int cmd) const {   // a relay column command
      Clk_t t = 0;
      for (const auto& e : m_hdb_cons[cmd]) {
        if (e.sib || e.lvl < m_pimid_rank_lv) continue;
        const int n = hdb_node(e.lvl, a);
        if (n < 0) continue;
        t = std::max(t, std::max(m_hdb_last[e.lvl][e.prev][n], m_rl_last[e.lvl][e.prev][n]) + e.val);
      }
      return t;
    }
    void rl_note(const AddrVec_t& a, int cmd) {
      for (int l = m_pimid_rank_lv; l <= m_hdb_top; l++) {
        auto& v = m_rl_last[l][cmd];
        if (v.empty()) continue;
        const int n = hdb_node(l, a);
        if (n >= 0) v[n] = m_clk;
      }
    }
    void rl_tick() {   // the bursts without a bank
      for (int k = 0; k < (int)m_rl_st.size(); k++) {
        if (m_rl_st[k].empty() || rl_host_waits(k)) continue;
        Clk_t t = 0;
        for (const auto& e : m_hdb_cons[m_rl_rd]) {
          if (e.sib || e.lvl != m_pimid_rank_lv) continue;
          t = std::max(t, std::max(m_hdb_last[e.lvl][e.prev][k], m_rl_last[e.lvl][e.prev][k]) + e.val);
        }
        if (m_clk < t) continue;
        if (!m_rl_last[m_pimid_rank_lv][m_rl_rd].empty()) m_rl_last[m_pimid_rank_lv][m_rl_rd][k] = m_clk;
        s_rl_state++;
        RlState& q = m_rl_st[k].front();
        if (--q.left <= 0) { auto cb = q.cb; m_rl_st[k].pop_front(); m_rl_stn--; if (cb) cb(); }
      }
    }
    /* PIMID (1.14.27): a TIMETABLE of another user of this channel's wires (memory.dram.timetable), for example transfers
     * between processing elements over the chips' own wires, which this controller does not time itself. It is a list of
     * phases (clocks, and the unit: the largest piece that cannot be cut). It starts at m_tt_at, at the first clock with no
     * host request in service. Policies: 1 observe (nothing changes; host service is counted), 2 hold (no host request
     * starts until the table is done), 3 yield (the host goes first: the table stops at the end of its unit when a host
     * request waits and goes on when none waits and none is in service). In service = a request's first command to the end
     * of its data burst. Maintenance (refresh) is not held and does not stop the table. */
    struct TtPhase { double ck, unit; };
    std::vector<TtPhase> m_tt;
    int m_tt_policy = 0;
    Clk_t m_tt_at = -1, m_tt_begin = -1, m_tt_end = -1, m_tt_busy = 0, m_tt_t0 = 0;
    bool m_tt_run = false, m_tt_closed = false, m_tt_edge = true;   // edge: the next clock starts a unit
    size_t m_tt_ph = 0;
    double m_tt_pos = 0, m_tt_upos = 0;   // clocks done in the phase and in the unit
    int m_tt_open = 0;                    // host requests with a command out and their burst not yet issued
    int m_tt_wl = 0;
    uint64_t s_tt_ran = 0, s_tt_stopped = 0, s_tt_stops = 0, s_tt_overlap = 0, s_tt_wait0 = 0;
    uint64_t s_tt_win_serv = 0, s_tt_all = 0, s_tt_all_serv = 0, s_tt_reqs = 0, s_tt_win_reqs = 0;
    bool tt_waiting() const {
      for (int b = 0; b < 3; b++) if (m_hdb_hc[b][0] + m_hdb_hc[b][1] > 0) return true;
      return false;
    }
    void tt_advance() {   // one clock of the table
      s_tt_ran++;
      m_tt_pos += 1.0; m_tt_upos += 1.0;
      m_tt_edge = false;
      const double eps = 1e-6;
      while (m_tt_ph < m_tt.size()) {
        const TtPhase& p = m_tt[m_tt_ph];
        if (m_tt_pos >= p.ck - eps) { m_tt_pos -= p.ck; if (m_tt_pos < 0) m_tt_pos = 0; m_tt_upos = m_tt_pos; m_tt_ph++; m_tt_edge = true; continue; }
        if (m_tt_upos >= p.unit - eps) { m_tt_upos -= p.unit; if (m_tt_upos < 0) m_tt_upos = 0; m_tt_edge = true; continue; }
        break;
      }
      if (m_tt_ph >= m_tt.size()) { m_tt_end = m_clk + 1; m_tt_run = false; m_tt_closed = false; }
    }
    void tt_tick() {
      if (m_tt_policy == 0 || m_tt_at < 0 || m_clk < m_tt_at) return;
      const bool serv = m_tt_open > 0 || m_clk < m_tt_busy;
      s_tt_all++; if (serv) s_tt_all_serv++;
      if (m_tt_end >= 0) { m_tt_closed = false; return; }
      if (m_tt_begin < 0) {
        if (m_tt_policy >= 2 && serv) { m_tt_closed = true; s_tt_wait0++; return; }
        m_tt_begin = m_clk; m_tt_run = true; s_tt_reqs = 0;
      }
      if (serv) s_tt_win_serv++;
      if (m_tt_policy == 3) {
        if (m_tt_run) { if (m_tt_edge && tt_waiting()) { m_tt_run = false; s_tt_stops++; } }
        else if (!serv && !tt_waiting()) m_tt_run = true;
        if (!m_tt_run) { m_tt_closed = false; s_tt_stopped++; return; }
      }
      m_tt_closed = m_tt_policy >= 2;
      if (serv) s_tt_overlap++;
      tt_advance();
      if (m_tt_end >= 0) { s_tt_win_reqs = s_tt_reqs; return; }
    }
    void tt_first(const Request& r) { if (m_tt_policy && pimid_is_host(r)) m_tt_open++; }   // the request's first command
    void tt_last(const Request& r) {                                                        // its column command
      if (!m_tt_policy || !pimid_is_host(r)) return;
      m_tt_open--; s_tt_reqs++;
      const Clk_t e = m_clk + (r.type_id == Request::Type::Write ? (Clk_t)(m_tt_wl + m_hdb_burst) : (Clk_t)m_dram->m_read_latency);
      if (e > m_tt_busy) m_tt_busy = e;
    }
    std::vector<int> m_bp_rl;                    // (1.14.27): [group] relay requests that wait: the elements' bypass limit holds for them too
    void hdb_count(ReqBuffer* b, const Request& r, int d) {
      if (m_rl_on && m_hdb_bp_on && pimid_is_relay(r) && (b == &m_read_buffer || b == &m_write_buffer || b == &m_active_buffer)) {
        const int g = hdb_node(m_bank_addr_idx, r.addr_vec);
        if (g >= 0 && g < m_bp_groups) m_bp_rl[g] += d;
        return;
      }
      if (!m_pimid_hdb || !pimid_is_host(r)) return;
      const int bi = (b == &m_read_buffer) ? 0 : (b == &m_write_buffer) ? 1 : (b == &m_active_buffer) ? 2 : -1;
      if (bi >= 0) {
        m_hdb_hc[bi][r.type_id == Request::Type::Write ? 1 : 0] += d;
        if (m_rl_on) {   // (1.14.27)
          const int k = rl_rank(r.addr_vec), hb = hdb_node(m_bank_addr_idx, r.addr_vec);
          if (k >= 0) m_rl_hw[k][bi] += d;
          if (hb >= 0 && hb < (int)m_rl_hb.size()) m_rl_hb[hb][bi] += d;
        }
        if (m_hdb_bp_on) {
          const int g = hdb_node(m_bank_addr_idx, r.addr_vec);
          if (g >= 0 && g < m_bp_groups) m_bp_wait[g][bi] += d;
        }
      }
    }
    bool hdb_bp_waiting(int g) const {
      return m_bp_wait[g][2] > 0 || m_bp_wait[g][m_hdb_wm ? 1 : 0] > 0 || (m_rl_on && m_bp_rl[g] > 0);
    }
    bool hdb_bp_held(int g) const {
      return hdb_bp_waiting(g) && m_bp_max[g] >= m_hdb_bypass_limit;
    }
    bool hdb_bp_blocks(const Request& r) const {
      if (!m_hdb_bp_on) return false;
      const int g = hdb_node(m_bank_addr_idx, r.addr_vec);
      return g >= 0 && g < m_bp_groups && hdb_bp_held(g);
    }
    void hdb_bp_reset_group(int g) {
      if (g < 0 || g >= m_bp_groups) return;
      const int base = g * m_pimid_ls;
      for (int c = 0; c < m_pimid_ls; c++) m_bp_counts[base + c] = 0;
      m_bp_max[g] = 0;
      m_bp_hold_since[g] = -1;
    }
    void hdb_bp_tick() {
      if (!m_hdb_bp_on) return;
      for (int g = 0; g < m_bp_groups; g++) {
        if (!hdb_bp_held(g)) { m_bp_hold_since[g] = -1; continue; }
        if (m_bp_hold_since[g] < 0) { m_bp_hold_since[g] = m_clk; continue; }
        if (m_clk - m_bp_hold_since[g] > 100000) {
          hdb_bp_reset_group(g);
          for (int c = 0; c < m_pimid_ls; c++) m_bp_counts[g * m_pimid_ls + c] = -1;   // below any limit: with a limit of 0 one PE
          m_bp_max[g] = -1;                                                            // column command passes before the next hold
          s_pimid_bp_lapses++;
          if (!m_bp_warned) {
            m_bp_warned = true;
            std::fprintf(stderr, "[dram] WARNING: channel %d host bypass limit: no host command for 100000 clocks, hold lapsed\n",
                         m_channel_id);
          }
        }
      }
    }
    void hdb_set_mode() {
      if (!m_pimid_hdb) return;
      const int nrd = m_hdb_hc[0][0] + m_hdb_hc[2][0], nwr = m_hdb_hc[1][1] + m_hdb_hc[2][1];
      const int wq = (m_hdb_wq_limit > 0) ? m_hdb_wq_limit : m_hdb_wq;
      const bool prev = m_hdb_wm;
      if (!m_hdb_wm) {
        if ((nrd == 0 && nwr > 0) ||
            (nwr > m_wr_high_watermark * wq && (m_hdb_drain_reads == 0 || m_hdb_turn_rd >= m_hdb_drain_reads)))
          m_hdb_wm = true;
      } else if (nwr == 0 ||
                 (nrd > 0 && (nwr < m_wr_low_watermark * wq ||
                              (m_hdb_drain_writes > 0 && m_hdb_turn_wr >= m_hdb_drain_writes)))) {
        m_hdb_wm = false;
      }
      if (m_hdb_wm != prev) {
        if (!prev) {
          if (m_hdb_turn_rd > 0) { s_hdb_rd_turns++; s_hdb_rd_turn_cmds += (uint64_t)m_hdb_turn_rd; }
        } else {
          if (m_hdb_turn_wr > 0) { s_hdb_wr_turns++; s_hdb_wr_turn_cmds += (uint64_t)m_hdb_turn_wr; }
        }
        m_hdb_turn_rd = 0;
        m_hdb_turn_wr = 0;
      }
    }
    /* A host request of the other direction waits for the mode before it opens a row or takes a column hit. A request that
     * has opened its row (the active buffer) is exempt: it finishes, so a row is never held by a request the mode keeps
     * waiting (a held row would hold a bank-scoped precharge and, behind it, the refresh). */
    bool hdb_dir_blocked(const Request& r, bool active) const {
      if (m_tt_closed && pimid_is_host(r)) return !active && !r.is_stat_updated;   // (1.14.27): the timetable has the wires; a request in service finishes
      return m_pimid_hdb && !active && pimid_is_host(r) && ((r.type_id == Request::Type::Write) != m_hdb_wm);
    }
    bool hdb_host(const Request& r, int cmd) const {
      return m_pimid_hdb && pimid_is_host(r) && cmd >= 0 && cmd < (int)m_hdb_col.size() && m_hdb_col[cmd];
    }
    /* the first clock the host data bus takes command cmd of r (-1: the bus does not bind it) */
    Clk_t hdb_ready_at(const Request& r, int cmd) const {
      if (m_rl_on && pimid_is_relay(r)) return (cmd >= 0 && cmd < (int)m_hdb_col.size() && m_hdb_col[cmd]) ? rl_ready_at(r.addr_vec, cmd) : (Clk_t)-1;   // (1.14.27)
      if (!hdb_host(r, cmd)) return (Clk_t)-1;
      const int bn = hdb_node(m_hdb_buslv, r.addr_vec);   // (1.14.22): this request's bus
      Clk_t t = (bn >= 0 && bn < (int)m_hdb_freeu.size()) ? m_hdb_freeu[bn] : 0;
      for (const auto& e : m_hdb_cons[cmd]) {
        const auto& last = m_hdb_last[e.lvl][e.prev];
        const int n = hdb_node(e.lvl, r.addr_vec);
        if (n < 0) continue;
        if (!e.sib) { if (last[n] + e.val > t) t = last[n] + e.val; continue; }
        const int c = m_hdb_radix[e.lvl], base = (n / c) * c;   // the siblings: the other nodes under the same parent
        for (int s = base; s < base + c; s++) if (s != n && last[s] + e.val > t) t = last[s] + e.val;
      }
      if (m_rl_on) t = std::max(t, rl_ready_at(r.addr_vec, cmd));   // (1.14.27): its rank's wires after the relay's bursts
      return t;
    }
    bool hdb_blocks(const Request& r, int cmd) const { return (hdb_host(r, cmd) || (m_rl_on && pimid_is_relay(r))) && m_clk < hdb_ready_at(r, cmd); }
    /* PIMID (1.12.151): LOCK-STEP host requests at the chip split. The replay sends a host request ONCE (chip 0's
     * address, source_id 1/3) and sets pimid_lockstep_chips; the controller drives every chip of the rank with it
     * as a DIMM controller does: one queue entry (buffer capacity, write-drain watermarks, scheduler), and each
     * command it needs is ONE rank-wide command -- one CA-bus slot, one burst on the data bus -- issued in the same
     * cycle to every chip that needs it (each chip keeps its own bank state, rows, tRRD/tFAW, power-down unit) and
     * only when every one of them is ready (so the request completes with its slowest chip). Where PE traffic has
     * left the chips in different states, the least advanced chips' command goes first (PRE, then ACT, then the
     * column command, which issues on all chips together). Every chip's ACT is counted (energy: 4 chip ACTs per
     * rank-wide ACT on a x8 DDR5 sub-channel); chips past 0 also in s_pimid_shadow_acts. Before (1.12.18) each chip
     * copy was its own request (source_id 4/6): 4 queue entries per host request. */
    int m_pimid_ls = 1, m_pimid_rank_lv = -1;
    uint64_t s_pimid_ca_cmds = 0, s_pimid_ca_acts = 0;
    std::vector<AddrVec_t> m_ls_a;   // the chips' addresses of the lock-step request last evaluated (ls_group_cmd)
    std::vector<uint8_t> m_ls_sel;   // the chips the group command goes to
    AddrVec_t m_ls_tmp;
    /* PIMID (1.14.19): the PuM activation ledger.  The window unit is the node
     * the part's spec places nFAW at (IDRAM::pimid_window_level), and the
     * ledger holds fractional activation tokens there: an ordinary ACT enters
     * 1.000 at the clock this controller issues it (pum_note_act, from the
     * 1.12.273 issue path), a PuM primitive its weighted amount (1.22 for an
     * AAP, 1.44 for a TRA under the default k = 0.22).  The window is nFAW
     * clocks wide and holds at most 4.000: while the tokens in it plus a new
     * request exceed 4.000, that request waits for the oldest token to leave.
     * The ledger also keeps the latest activation per window unit and bank
     * group, so tRRD spaces a PuM primitive from the unit's latest ordinary
     * ACT and an ordinary ACT from the latest PuM start (nRRD_S across bank
     * groups, nRRD_L within one).  The ordinary-only case is untouched: the
     * gate below is off until the first PuM primitive starts, and a run with
     * no PuM record never reaches this code. */
    struct PumTok { Clk_t at = 0; int64_t milli = 0; };
    std::map<int, std::deque<PumTok>> m_pum_win;
    std::map<int, Clk_t> m_pum_last_act, m_pum_last_pum;
    std::map<std::pair<int, int>, Clk_t> m_pum_last_act_bg, m_pum_last_pum_bg;
    bool m_pum_seen = false;
    /* (1.14.19) the PuM cell flag: the ledger is filled from the run's first
     * ordinary ACT when the configuration selects the command model, so a
     * cell's first primitive joins a window that already holds those ACTs.  A
     * run without a PuM record never reads the ledger (m_pum_seen stays
     * false). */
    bool m_pimid_pum_cell = false;
    /* (1.14.19) the bank hold of a PuM primitive, for the refresh gate: flat
     * bank -> the tick its occupancy ends.  The hold lives in Ramulator's own
     * node ready clocks; this map is the query the refresh scheduler needs
     * (Ramulator has no "is a PuM primitive on this bank" state). */
    std::map<int, Clk_t> m_pum_bank_free;
    /* (1.14.19) the bank's row closed by a PuM PRE is not reopened before the
     * part's tRP; the replay books that turn as the row close (pre). */
    std::map<int, Clk_t> m_pum_pre_until;
    /* (1.14.19) refresh: the part's all-bank refresh command, the tick its
     * tRFC ends, the last refresh command issued and the overlap check. */
    int m_pum_ref_cmd = -1;
    /* (1.14.19) per refresh unit (the window unit: a rank on DDR5, a
     * pseudo-channel on HBM3), the tick its tRFC ends.  A single controller-
     * wide tick blocked a primitive on refreshes of other ranks and, with
     * sixteen ranks refreshing, could starve it. */
    std::map<int, Clk_t> m_pum_ref_busy;
    Clk_t m_pum_ref_busy_all = -1;   // a refresh at a scope coarser than the window unit covers every unit
    uint64_t s_pum_ref_cmds = 0, s_pum_ref_overlap = 0, s_pum_act_win = 0, s_pum_act_trrd = 0;
    /* (1.14.19) a power-down unit that holds a PuM primitive is kept awake
     * until the primitive's occupancy ends (the ordinary queues do not see
     * the primitive).  The idle timer starts at that end (pd_tick), and the
     * unit remembers that a PuM primitive last touched it, so the power-down
     * entries that follow a primitive and the exits a primitive takes can be
     * counted apart from ordinary traffic. */
    std::vector<Clk_t> m_pd_pum_free;
    std::vector<uint8_t> m_pd_pum_touched;
    uint64_t s_pum_pd_entries = 0, s_pum_pd_exits = 0;
    /* (1.14.19) pim.pe.pum.subarrays: parallel.  The unit of PuM occupancy is
     * the subarray, a part with per-subarray row-address latches (SALP).  A
     * primitive holds only its own subarray (or, for a LISA copy, every
     * subarray from its source to its destination), leaves an ordinary open
     * row in another subarray untouched, and is kept out of the bank node's
     * ready clocks and timing history: the bank's tRC must not hold ordinary
     * ACTs in the bank's other subarrays.  The table below is the hold. */
    bool m_pum_parallel = false;
    int m_pum_subarrays = 1;
    int m_pum_sub_rows = 1;
    int m_pum_row_level = -1;
    struct PumSubState { Clk_t busy = 0; Clk_t act = 0; Clk_t pre = 0; PimidReadyCauses ord_rc{}; };
    std::map<std::pair<int, int>, PumSubState> m_pum_sub;      // (flat bank, subarray) -> hold & ord ready causes
    std::map<std::pair<int, int>, Clk_t> m_pum_sub_hold;       // (flat bank, subarray) -> occupancy end, for refresh
    std::map<std::pair<int, int>, Clk_t> m_pum_dbg_ord_act, m_pum_dbg_ord_pre;   // (1.14.19) PIMID_DEBUG_CHECKS only
    std::map<std::pair<int, int>, std::deque<std::pair<Clk_t, Clk_t>>> m_pum_dbg_holds;
    uint64_t s_pum_prim_overlap = 0, s_pum_ord_overlap = 0, s_pum_pre_closed = 0, s_pum_sub_timing_viol = 0;
    int pum_sub_of(const AddrVec_t& a) {
      if (!m_pum_parallel || m_pum_sub_rows <= 0 || m_pum_row_level < 0 || m_pum_row_level >= (int)a.size()) return -1;
      const int r = (a[m_pum_row_level] < 0) ? -1 : a[m_pum_row_level];
      if (r < 0) return -1;
      return std::min(r / m_pum_sub_rows, m_pum_subarrays - 1);
    }
    /* (1.14.19) parallel: raise subarray (f, s)'s bank-level ACT ready causes
     * by whatever issue_command raised on the bank node; commands to other
     * subarrays never alter this entry.  Under PIMID_DEBUG_CHECKS, also keeps
     * the last ordinary ACT and PRE clocks independently for the check. */
    void pum_raise_sub_rc(int f, int s, const PimidReadyCauses& bef, const PimidReadyCauses& aft) {
      if (f < 0 || s < 0) return;
      auto raise = [](Clk_t& dst, Clk_t b, Clk_t a) {
        if (a > b && a > dst) dst = a;
      };
      PimidReadyCauses& dst = m_pum_sub[std::make_pair(f, s)].ord_rc;
      raise(dst.bank, bef.bank, aft.bank);
      raise(dst.pre, bef.pre, aft.pre);
      raise(dst.trrd, bef.trrd, aft.trrd);
      raise(dst.refresh, bef.refresh, aft.refresh);
    }
    void pum_issue_dram(int cmd, const AddrVec_t& av, bool ordinary) {
      if (!m_pum_parallel || !m_dram || m_dram->m_command_meta(cmd).is_refreshing) {
        m_dram->issue_command(cmd, av);
        return;
      }
      static const bool pum_dbg = std::getenv("PIMID_DEBUG_CHECKS") != nullptr;
      const auto& meta = m_dram->m_command_meta(cmd);
      const int act = m_dram->pimid_act_command();
      const int f = pum_bank_flat(av);
      if (f >= 0) {
        int s = -1;
        if (meta.is_closing && !meta.is_accessing) {
          const int orow = m_dram->pimid_open_row(av);
          if (orow >= 0) s = std::min(orow / std::max(1, m_pum_sub_rows), m_pum_subarrays - 1);
        } else {
          s = pum_sub_of(av);
        }
        if (s >= 0) {
          if (ordinary && pum_dbg) {
            if (meta.is_opening) m_pum_dbg_ord_act[std::make_pair(f, s)] = m_clk;
            else if (meta.is_closing && !meta.is_accessing) m_pum_dbg_ord_pre[std::make_pair(f, s)] = m_clk;
          }
          if (act >= 0) {
            PimidReadyCauses bef{}, aft{};
            m_dram->pimid_bank_ready_causes(act, av, bef);
            m_dram->issue_command(cmd, av);
            m_dram->pimid_bank_ready_causes(act, av, aft);
            pum_raise_sub_rc(f, s, bef, aft);
            return;
          }
        }
        m_dram->issue_command(cmd, av);
        return;
      }
      if (meta.is_closing && !meta.is_accessing && m_bank_addr_idx >= 0 && !av.empty()) {
        struct BankSnap { int g; int s; AddrVec_t av; PimidReadyCauses bef; };
        std::vector<BankSnap> snaps;
        AddrVec_t tmp = av;
        if ((int)tmp.size() <= m_bank_addr_idx) tmp.resize(m_bank_addr_idx + 1, -1);
        const int n = (int)m_pl_bank_ver.size();
        for (int g = 0; g < n; g++) {
          if (!pum_scope_match(g, av)) continue;
          int r = g;
          for (int l = m_bank_addr_idx; l >= 0; l--) {
            const int c = std::max(1, m_pl_bank_radix[l]);
            tmp[l] = r % c; r /= c;
          }
          const int orow = m_dram->pimid_open_row(tmp);
          if (orow >= 0) {
            const int s = std::min(orow / std::max(1, m_pum_sub_rows), m_pum_subarrays - 1);
            if (ordinary && pum_dbg) m_pum_dbg_ord_pre[std::make_pair(g, s)] = m_clk;
            if (act >= 0) {
              BankSnap snap{g, s, tmp, {}};
              m_dram->pimid_bank_ready_causes(act, snap.av, snap.bef);
              snaps.push_back(std::move(snap));
            }
          }
        }
        m_dram->issue_command(cmd, av);
        for (const auto& snap : snaps) {
          PimidReadyCauses aft{};
          m_dram->pimid_bank_ready_causes(act, snap.av, aft);
          pum_raise_sub_rc(snap.g, snap.s, snap.bef, aft);
        }
        return;
      }
      m_dram->issue_command(cmd, av);
    }
    bool pum_sub_held(const AddrVec_t& a) {
      if (!m_pum_parallel || a.empty()) return false;
      const int f = pum_bank_flat(a);
      if (f < 0) return pum_any_held(a);
      const int s = pum_sub_of(a);
      if (s < 0) {
        for (const auto& kv : m_pum_sub_hold)
          if (kv.first.first == f && kv.second > m_clk) return true;
        return false;
      }
      auto it = m_pum_sub_hold.find(std::make_pair(f, s));
      return it != m_pum_sub_hold.end() && it->second > m_clk;
    }

    int pum_unit(const AddrVec_t& a) {
      const int wl = m_dram->pimid_window_level();
      if (wl < 0) return 0;
      int u = 0;
      for (int l = 1; l <= wl && l < (int)a.size(); l++) {
        const int c = std::max(1, m_dram->m_organization.count[l]);
        const int v = (a[l] < 0) ? 0 : a[l];
        u = u * c + v;
      }
      return u;
    }
    int pum_bg(const AddrVec_t& a) {
      const int l = m_dram->pimid_level("bankgroup");
      if (l < 0 || l >= (int)a.size()) return -1;
      return (a[l] < 0) ? 0 : a[l];
    }
    int64_t pum_nfaw() { const int n = m_dram->pimid_timing("nFAW"); return n > 0 ? n : 0; }
    int64_t pum_nrrds() { const int n = m_dram->pimid_timing("nRRDS"); return n > 0 ? n : 0; }
    int64_t pum_nrrdl() { const int n = m_dram->pimid_timing("nRRDL"); return n > 0 ? n : pum_nrrds(); }
    /* the first tick at or after `at` at which the window can take `milli`
     * tokens; with insert, the tokens enter there. */
    Clk_t pum_ledger( int unit, int64_t milli, Clk_t at, bool insert) {
      const int64_t nfaw = pum_nfaw();
      if (nfaw <= 0 || milli <= 0) return at;
      auto& q = m_pum_win[unit];
      auto drop = [&q, nfaw](Clk_t t) {
        while (!q.empty() && q.front().at + nfaw <= t) q.pop_front();
      };
      drop(at);
      int64_t sum = 0;
      for (const auto& e : q) sum += e.milli;
      Clk_t ready = at;
      while (sum + milli > 4000 && !q.empty()) {
        const Clk_t t = q.front().at + nfaw;
        if (t > ready) ready = t;
        drop(ready);
        sum = 0;
        for (const auto& e : q) sum += e.milli;
      }
      if (insert) q.push_back(PumTok{ready, milli});
      return ready;
    }
    /* (1.14.19) the flat bank of a: the index the hold map and the refresh
     * scope use (the same flat order pimid_bank_parallel's scheduler keeps). */
    int pum_bank_flat(const AddrVec_t& a) {
      pl_setup();
      int f = 0;
      for (int l = 0; l <= m_bank_addr_idx; l++) {
        if (l >= (int)a.size() || a[l] < 0) return -1;
        f = f * m_pl_bank_radix[l] + a[l];
      }
      return f;
    }
    /* whether flat bank f is inside the scope of a (a[l] < 0: any) */
    bool pum_scope_match(int flat, const AddrVec_t& a) const {
      int r = flat;
      for (int l = m_bank_addr_idx; l >= 0; l--) {
        const int c = std::max(1, m_pl_bank_radix[l]);
        const int v = r % c; r /= c;
        if (l < (int)a.size() && a[l] >= 0 && a[l] != v) return false;
      }
      return true;
    }
    bool pum_any_held(const AddrVec_t& a) {
      if (m_pum_parallel) {
        /* (1.14.19) a refresh is blocked when any subarray of a bank it
         * covers is held.  Expired entries are pruned here, so the table holds
         * the subarrays a primitive holds now. */
        for (auto it = m_pum_sub_hold.begin(); it != m_pum_sub_hold.end();) {
          if (it->second <= m_clk) { it = m_pum_sub_hold.erase(it); continue; }
          if (pum_scope_match(it->first.first, a)) return true;
          ++it;
        }
        return false;
      }
      if (m_pum_bank_free.empty()) return false;
      for (const auto& kv : m_pum_bank_free)
        if (kv.second > m_clk && pum_scope_match(kv.first, a)) return true;
      return false;
    }
    void pum_note_hold(const AddrVec_t& a, Clk_t until, int sub_lo = -1, int sub_hi = -1, Clk_t since = -1) {
      const int f = pum_bank_flat(a);
      if (f < 0) return;
      if (m_pum_parallel) {
        static const bool pum_dbg = std::getenv("PIMID_DEBUG_CHECKS") != nullptr;
        const int s = pum_sub_of(a);
        int lo = (sub_lo >= 0) ? sub_lo : s, hi = (sub_hi >= 0) ? sub_hi : s;
        if (lo < 0) return;
        lo = std::max(0, std::min(lo, m_pum_subarrays - 1));
        hi = std::max(lo, std::min(hi, m_pum_subarrays - 1));
        const Clk_t s0 = (since >= 0) ? since : m_clk;
        if (pum_dbg && lo < hi) {
          static int said_lisa = 0;
          if (said_lisa++ < 8)
            std::fprintf(stderr, "[pumdbg] hold bank=%d sub=%d..%d clk=%lld..%lld\n",
                         f, lo, hi, (long long)s0, (long long)until);
        }
        for (int u = lo; u <= hi; u++) {
          const auto key = std::make_pair(f, u);
          if (pum_dbg) {
            auto& hv = m_pum_dbg_holds[key];
            for (auto it = hv.begin(); it != hv.end(); ) {
              if (it->second <= s0) it = hv.erase(it);
              else ++it;
            }
            for (const auto& iv : hv) {
              if (iv.first < until && s0 < iv.second) { s_pum_prim_overlap++; break; }
            }
            hv.push_back(std::make_pair(s0, until));
          }
          Clk_t& h = m_pum_sub_hold[key];
          h = std::max(h, until);
        }
        return;
      }
      auto it = m_pum_bank_free.find(f);
      if (it == m_pum_bank_free.end()) m_pum_bank_free.emplace(f, until);
      else it->second = std::max(it->second, until);
    }
    /* (1.14.19) a queued refresh at the head of the priority buffer stops every
     * ordinary ACT while no primitive holds a bank it covers (schedule_request
     * and pimid_tick_bank_parallel); a PuM ACT follows the exact same rule. */
    bool pum_ref_pending() {
      if (m_pum_ref_cmd < 0 || m_priority_buffer.size() == 0) return false;
      const auto head = m_priority_buffer.begin();
      return head->final_command == m_pum_ref_cmd && !pum_any_held(head->addr_vec);
    }
    /* a refresh command the scheduler may not issue now because a primitive
     * holds one of the banks it covers; it is left queued, not used to stop
     * the channel's other traffic. */
    int64_t pum_nrfc() {   // (1.14.19) the part names tRFC per density: nRFC1 first
      for (const char* n : {"nRFC", "nRFC1", "nRFC2", "nRFCsb"}) {
        const int v = m_dram->pimid_timing(n);
        if (v > 0) return v;
      }
      return 0;
    }
    void pum_ref_note(int cmd, const AddrVec_t& a) {   // (1.14.19)
      const int64_t nrfc = pum_nrfc();
      if (nrfc <= 0) return;
      const int wl = m_dram->pimid_window_level();
      const int scope = (cmd >= 0 && cmd < (int)m_dram->m_commands.size()) ? m_dram->m_command_scopes(cmd) : -1;
      if (wl >= 0 && scope >= 0 && scope < wl)
        m_pum_ref_busy_all = std::max(m_pum_ref_busy_all, m_clk + nrfc);
      else {
        auto& b = m_pum_ref_busy[pum_unit(a)];
        b = std::max(b, m_clk + nrfc);
      }
    }
    bool pum_ref_blocked(int cmd, const AddrVec_t& a) {
      return cmd >= 0 && cmd < (int)m_dram->m_commands.size() && m_dram->m_command_meta(cmd).is_refreshing && pum_any_held(a);
    }
    /* a power-down unit holding a primitive exits and waits tXP, as an
     * ordinary request would wake it; returns the wake tick or -1. */
    Clk_t pum_pd_wake_at(const AddrVec_t& a) {
      if (!m_pimid_pd || m_pd_in.empty()) return -1;
      const int u = pd_unit(a);
      if (u < 0 || u >= (int)m_pd_in.size()) return -1;
      if (m_pd_in[u]) {
        m_pd_in[u] = 0;
        s_pimid_pd_cycles += (uint64_t)(m_clk - m_pd_since[u]);
        s_pimid_pd_exits++;
        s_pum_pd_exits++;   /* (1.14.19) a primitive took this exit */
        m_pd_wake[u] = m_clk + m_pimid_pd_txp;
        /* (1.14.19) the exit restarts the idle timer: without this the unit
         * re-entered power-down on the next tick (its last activity was long
         * ago) and a primitive waiting at tXP never found it awake. */
        m_pd_last[u] = m_clk;
        if (u < (int)m_pd_pum_free.size()) m_pd_pum_free[u] = std::max(m_pd_pum_free[u], m_pd_wake[u] + 1);
      }
      return (m_clk < m_pd_wake[u]) ? m_pd_wake[u] : -1;
    }
    void pum_pd_hold(const AddrVec_t& a, Clk_t until) {
      if (!m_pimid_pd || m_pd_pum_free.empty()) return;
      const int u = pd_unit(a);
      if (u >= 0 && u < (int)m_pd_pum_free.size()) {
        m_pd_pum_free[u] = std::max(m_pd_pum_free[u], until);
        m_pd_pum_touched[u] = 1;   /* (1.14.19) a power-down entry after this is a PuM entry */
      }
    }
    /* the earliest clock an ordinary ACT to a may issue (0: no gate).  It is
     * the ledger's capacity for 1.000 and the part's tRRD from the unit's
     * latest PuM primitive; cause (1 window, 2 tRRD) names the later bound. */
    Clk_t pum_gate_act(const AddrVec_t& a, int* cause = nullptr) {
      if (cause) *cause = 0;
      /* (1.14.19) parallel: an ordinary ACT in a subarray a primitive still
       * holds (its tRC) waits, in its own request, without holding the bank. */
      Clk_t sub_at = 0;
      if (m_pum_parallel) {
        const int f = pum_bank_flat(a);
        const int s = pum_sub_of(a);
        if (f >= 0 && s >= 0) {
          auto it = m_pum_sub.find(std::make_pair(f, s));
          if (it != m_pum_sub.end() && it->second.act > m_clk) sub_at = it->second.act;
        }
      }
      if (!m_pum_seen) return sub_at;
      const int u = pum_unit(a);
      Clk_t t = pum_ledger(u, 1000, m_clk, false);
      int c = (t > m_clk) ? 1 : 0;
      Clk_t trrd = 0;
      auto iu = m_pum_last_pum.find(u);
      if (iu != m_pum_last_pum.end()) trrd = std::max(trrd, iu->second + pum_nrrds());
      const int bg = pum_bg(a);
      if (bg >= 0) {
        auto ib = m_pum_last_pum_bg.find(std::make_pair(u, bg));
        if (ib != m_pum_last_pum_bg.end()) trrd = std::max(trrd, ib->second + pum_nrrdl());
      }
      if (trrd > t) { t = trrd; c = 2; }
      if (sub_at > t) { t = sub_at; c = 3; }
      if (cause) *cause = c;
      return std::max<Clk_t>(0, t);
    }
    /* an ordinary ACT issued now: 1.000 into the ledger, and the unit's and
     * bank group's latest activation for the PuM side of tRRD.  From the
     * 1.12.273 issue path, at the clock the command issues.  Only a cell that
     * selected the command model fills the ledger from the start: an
     * ordinary-only run never touches it. */
    void pum_note_act(const AddrVec_t& a) {
      if (!m_pimid_pum_cell && !m_pum_seen) return;
      const int u = pum_unit(a);
      pum_ledger(u, 1000, m_clk, true);
      m_pum_last_act[u] = m_clk;
      const int bg = pum_bg(a);
      if (bg >= 0) m_pum_last_act_bg[std::make_pair(u, bg)] = m_clk;
    }
    /* (1.14.19) parallel: one primitive in subarray s of the bank (a LISA copy
     * spans lo..hi).  It waits for the previous primitive of every subarray it
     * occupies and that primitive's tRC, and for an ordinary ACT or PRE to s
     * that the bank node still times; a row open in another subarray stays
     * open.  Its activation enters the rank and bank-group history but not the
     * bank's, and it holds only its subarrays. */
    bool pimid_pum_try_parallel(const AddrVec_t& a, uint32_t tokens_milli, int mode, Clk_t dur,
                                Clk_t& end, int& cause, Clk_t& cause_at, int sub_lo, int sub_hi) {
      if (!m_dram || a.empty() || dur <= 0) return false;
      const int act = m_dram->pimid_act_command();
      const int pre = m_dram->pimid_command("PRE");
      if (act < 0) return false;
      const int f = pum_bank_flat(a);
      const int s = pum_sub_of(a);
      if (f < 0 || s < 0) return false;
      int lo = (sub_lo >= 0) ? sub_lo : s, hi = (sub_hi >= 0) ? sub_hi : s;
      lo = std::max(0, std::min(lo, m_pum_subarrays - 1));
      hi = std::max(lo, std::min(hi, m_pum_subarrays - 1));
      const bool exempt = (mode == 3);
      const int rd = m_dram->pimid_command("RD");
      const bool open = (rd >= 0) && m_dram->check_node_open(rd, a);
      if (open) {
        /* (1.14.19) only a row in this subarray is closed; the bank node's open
         * row names its subarray.  A row in another subarray stays open. */
        const int orow = m_dram->pimid_open_row(a);
        const int os = (orow >= 0) ? std::min(orow / std::max(1, m_pum_sub_rows), m_pum_subarrays - 1) : -1;
        if (os < 0 || (os >= lo && os <= hi)) {
          if (pre < 0) return false;
          const Clk_t pr = m_dram->pimid_ready_at(pre, a);
          if (pr > m_clk) { cause = PUM_WAIT_PRE; cause_at = pr; return false; }
          pum_issue_dram(pre, a, false);
          pl_bump(a);   // (1.14.19) PuM PRE closed the bank's row; invalidate cached prerequisites
          s_pum_pre_closed++;
          const int64_t nrp = m_dram->pimid_timing("nRP");
          if (nrp > 0) {
            PumSubState& st = m_pum_sub[std::make_pair(f, (os >= 0) ? os : s)];
            st.pre = std::max(st.pre, m_clk + nrp);
          }
          cause = PUM_WAIT_PRE; cause_at = m_clk + 1;   /* the ACT follows after the part's tRP */
          return false;
        }
      }
      Clk_t pre_at = -1;
      Clk_t ref_at = -1;
      for (int v = lo; v <= hi; v++) {
        auto ip = m_pum_sub.find(std::make_pair(f, v));
        if (ip != m_pum_sub.end() && ip->second.pre > m_clk) pre_at = std::max(pre_at, ip->second.pre);
      }
      /* (1.14.19) honour every non-window timing entry above the bank level
       * (channel, rank, bank group: PREA->ACT nRP, nRRD_S/L, refresh) as
       * serial does, and at the bank level only each subarray's own ordinary
       * constraints (plus bank-level refresh). */
      PimidReadyCauses above_rc{}, bank_rc{};
      const int bank_lv = m_dram->pimid_level("bank");
      if (bank_lv >= 0) {
        m_dram->pimid_ready_causes_above(act, a, bank_lv, above_rc);
        m_dram->pimid_bank_ready_causes(act, a, bank_rc);
      } else {
        m_dram->pimid_ready_causes_other(act, a, above_rc);
      }
      if (above_rc.pre > m_clk) pre_at = std::max(pre_at, above_rc.pre);
      Clk_t bank_at = (above_rc.bank > 0) ? above_rc.bank : 0;
      Clk_t dram_trrd_at = (above_rc.trrd > 0) ? above_rc.trrd : 0;
      for (int v = lo; v <= hi; v++) {
        auto is = m_pum_sub.find(std::make_pair(f, v));
        if (is == m_pum_sub.end()) continue;
        const PimidReadyCauses& orc = is->second.ord_rc;
        if (orc.pre > m_clk) pre_at = std::max(pre_at, orc.pre);
        if (orc.trrd > 0) dram_trrd_at = std::max(dram_trrd_at, orc.trrd);
        if (orc.bank > 0) bank_at = std::max(bank_at, orc.bank);
        if (orc.refresh > m_clk) ref_at = std::max(ref_at, orc.refresh);
      }
      /* the refresh a primitive must wait for (as serial) */
      const int u = pum_unit(a);
      if (m_pum_ref_busy_all > m_clk) ref_at = std::max(ref_at, m_pum_ref_busy_all);
      auto ir = m_pum_ref_busy.find(u);
      if (ir != m_pum_ref_busy.end() && ir->second > m_clk) ref_at = std::max(ref_at, ir->second);
      if (above_rc.refresh > m_clk) ref_at = std::max(ref_at, above_rc.refresh);
      if (bank_rc.refresh > m_clk) ref_at = std::max(ref_at, bank_rc.refresh);
      if (pum_ref_pending()) {
        const int64_t nrfc = pum_nrfc();
        ref_at = std::max(ref_at, m_clk + std::max<Clk_t>(1, nrfc));
      }
      Clk_t pd_at = -1;
      const Clk_t pdw = pum_pd_wake_at(a);
      if (pdw > m_clk) pd_at = pdw;
      /* (1.14.19) the subarray's previous primitive: its occupancy and tRC */
      Clk_t sub_at = 0;
      for (int v = lo; v <= hi; v++) {
        auto is = m_pum_sub.find(std::make_pair(f, v));
        if (is != m_pum_sub.end()) sub_at = std::max(sub_at, std::max(is->second.busy, is->second.act));
      }
      /* tRRD from the latest activation, ordinary or PuM (all subarrays) */
      const int bg = pum_bg(a);
      Clk_t trrd_at = dram_trrd_at;
      if (!exempt) {
        auto ia = m_pum_last_act.find(u);
        if (ia != m_pum_last_act.end()) trrd_at = std::max(trrd_at, ia->second + pum_nrrds());
        auto ip = m_pum_last_pum.find(u);
        if (ip != m_pum_last_pum.end()) trrd_at = std::max(trrd_at, ip->second + pum_nrrds());
        if (bg >= 0) {
          auto ib = m_pum_last_act_bg.find(std::make_pair(u, bg));
          if (ib != m_pum_last_act_bg.end()) trrd_at = std::max(trrd_at, ib->second + pum_nrrdl());
          auto ipb = m_pum_last_pum_bg.find(std::make_pair(u, bg));
          if (ipb != m_pum_last_pum_bg.end()) trrd_at = std::max(trrd_at, ipb->second + pum_nrrdl());
        }
      }
      const Clk_t bank_sub_at = std::max(bank_at, sub_at);
      const Clk_t base = std::max(std::max(std::max(m_clk, bank_sub_at),
                                           std::max(std::max(ref_at, pd_at), trrd_at)), pre_at);
      Clk_t win_at = base;
      if (!exempt) win_at = pum_ledger(u, (int64_t)tokens_milli, base, false);
      const Clk_t start = std::max(base, win_at);
      if (start > m_clk) {
        Clk_t at = m_clk;
        int why = PUM_WAIT_NONE;
        auto take = [&](int c, Clk_t t) {
          if (t > m_clk && (t > at || (t == at && c < why))) { at = t; why = c; }
        };
        take(PUM_WAIT_REFRESH, ref_at);
        take(PUM_WAIT_PD, pd_at);
        take(PUM_WAIT_PRE, pre_at);
        take(PUM_WAIT_BANK, bank_sub_at);
        take(PUM_WAIT_TRRD, trrd_at);
        take(PUM_WAIT_WINDOW, win_at);
        cause = why; cause_at = at;
        return false;
      }
      if (!exempt) {
        pum_ledger(u, (int64_t)tokens_milli, start, true);
        m_pum_last_pum[u] = start;
        if (bg >= 0) m_pum_last_pum_bg[std::make_pair(u, bg)] = start;
        /* the rank and bank-group history, not the bank's: the bank's tRC
         * must not hold ordinary ACTs in the other subarrays. */
        m_dram->pimid_pum_timing_above(act, a, start, m_dram->pimid_level("bank"));
      }
      m_pum_seen = true;
      const int64_t nrc = m_dram->pimid_timing("nRC");
      static const bool pum_dbg = std::getenv("PIMID_DEBUG_CHECKS") != nullptr;
      if (pum_dbg) {
        const int rp_raw = m_dram->pimid_timing("nRP");
        const int64_t nrp_v = (rp_raw > 0) ? rp_raw : m_dram->pimid_timing("nRPpb");
        bool bad = false;
        for (int v = lo; v <= hi && !bad; v++) {
          const auto key = std::make_pair(f, v);
          auto ia = m_pum_dbg_ord_act.find(key);
          if (ia != m_pum_dbg_ord_act.end() && nrc > 0 && start < ia->second + nrc) bad = true;
          auto ip = m_pum_dbg_ord_pre.find(key);
          if (ip != m_pum_dbg_ord_pre.end() && nrp_v > 0 && start < ip->second + nrp_v) bad = true;
        }
        if (bad) s_pum_sub_timing_viol++;
      }
      const Clk_t act_until = start + std::max<Clk_t>(dur, nrc > 0 ? nrc : dur);
      for (int v = lo; v <= hi; v++) {
        PumSubState& st = m_pum_sub[std::make_pair(f, v)];
        st.busy = std::max(st.busy, start + dur);
        st.act = std::max(st.act, act_until);
      }
      pum_note_hold(a, start + dur, lo, hi, start);
      pum_pd_hold(a, start + dur);
      end = start + dur;
      cause_at = start;
      return true;
    }
    /* one PuM primitive: close an open row, obey refresh and power-down, then
     * take the bank (see IDRAMController::pimid_pum_try).  cause/cause_at say
     * why it could not start: the constraint that ends last, ties broken in
     * the PumWaitCause order (refresh, power-down, pre, bank, tRRD, window). */
    bool pimid_pum_try(const AddrVec_t& a, uint32_t tokens_milli, int mode, Clk_t dur, Clk_t& end,
                       int& cause, Clk_t& cause_at, int sub_lo, int sub_hi) override {
      cause = PUM_WAIT_NONE; cause_at = m_clk;
      /* (1.14.19) with pim.pe.pum.subarrays: parallel the primitive's
       * occupancy is its subarray(s); the serial path below is untouched. */
      if (m_pum_parallel) return pimid_pum_try_parallel(a, tokens_milli, mode, dur, end, cause, cause_at, sub_lo, sub_hi);
      if (!m_dram || a.empty() || dur <= 0) return false;
      const int act = m_dram->pimid_act_command();
      const int pre = m_dram->pimid_command("PRE");
      if (act < 0) return false;
      const bool exempt = (mode == 3);
      const int rd = m_dram->pimid_command("RD");
      const bool open = (rd >= 0) && m_dram->check_node_open(rd, a);
      if (open) {
        if (pre < 0) return false;
        const Clk_t pr = m_dram->pimid_ready_at(pre, a);
        if (pr > m_clk) { cause = PUM_WAIT_PRE; cause_at = pr; return false; }
        m_dram->issue_command(pre, a);
        pl_bump(a);   // (1.14.19) PuM PRE closed the bank's row; invalidate cached prerequisites
        const int f = pum_bank_flat(a);
        const int64_t nrp = m_dram->pimid_timing("nRP");
        if (f >= 0 && nrp > 0) m_pum_pre_until[f] = std::max(m_pum_pre_until[f], m_clk + nrp);
        cause = PUM_WAIT_PRE; cause_at = m_clk + 1;   /* the ACT follows after the part's tRP */
        return false;
      }
      /* the row a PuM PRE just closed waits out the part's tRP, and every
       * non-window constraint is attributed to its causing rule */
      Clk_t pre_at = -1;
      {
        const int f = pum_bank_flat(a);
        auto ip = (f >= 0) ? m_pum_pre_until.find(f) : m_pum_pre_until.end();
        if (ip != m_pum_pre_until.end() && ip->second > m_clk) pre_at = ip->second;
      }
      PimidReadyCauses rc{};
      m_dram->pimid_ready_causes_other(act, a, rc);
      if (rc.pre > m_clk) pre_at = std::max(pre_at, rc.pre);
      /* (1.14.19) The refresh a primitive must wait for, kept separate from
       * power-down: a refresh in progress on its unit (the part's tRFC,
       * recorded when the refresh issued) or one that can issue now (its
       * tRFC follows).  The bank's ready clocks also carry the refresh; the
       * accounting books it to the refresh cause, not to the bank.  The
       * explicit maintenance gate is the scheduler's (a refresh is issued
       * before the primitive and never during its bank hold). */
      const int u = pum_unit(a);
      Clk_t ref_at = -1;
      if (m_pum_ref_busy_all > m_clk) ref_at = m_pum_ref_busy_all;
      auto ir = m_pum_ref_busy.find(u);
      if (ir != m_pum_ref_busy.end() && ir->second > m_clk) ref_at = std::max(ref_at, ir->second);
      if (rc.refresh > m_clk) ref_at = std::max(ref_at, rc.refresh);
      if (pum_ref_pending()) {
        const int64_t nrfc = pum_nrfc();
        ref_at = std::max(ref_at, m_clk + std::max<Clk_t>(1, nrfc));
      }
      /* (1.14.19) a rank in power-down exits at its tXP first; the exit is
       * its own cause, not a refresh. */
      Clk_t pd_at = -1;
      const Clk_t pdw = pum_pd_wake_at(a);
      if (pdw > m_clk) pd_at = pdw;
      /* the bank's own ready clocks and tRC, without the part's fixed window
       * (the ledger is the window for a primitive) */
      const Clk_t bank_at = (rc.bank > 0) ? rc.bank : 0;
      /* tRRD from the unit's latest activation, ordinary or PuM */
      const int bg = pum_bg(a);
      Clk_t trrd_at = (rc.trrd > 0) ? rc.trrd : 0;
      if (!exempt) {
        auto ia = m_pum_last_act.find(u);
        if (ia != m_pum_last_act.end()) trrd_at = std::max(trrd_at, ia->second + pum_nrrds());
        auto ip = m_pum_last_pum.find(u);
        if (ip != m_pum_last_pum.end()) trrd_at = std::max(trrd_at, ip->second + pum_nrrds());
        if (bg >= 0) {
          auto ib = m_pum_last_act_bg.find(std::make_pair(u, bg));
          if (ib != m_pum_last_act_bg.end()) trrd_at = std::max(trrd_at, ib->second + pum_nrrdl());
          auto ipb = m_pum_last_pum_bg.find(std::make_pair(u, bg));
          if (ipb != m_pum_last_pum_bg.end()) trrd_at = std::max(trrd_at, ipb->second + pum_nrrdl());
        }
      }
      const Clk_t base = std::max(std::max(std::max(m_clk, bank_at),
                                           std::max(std::max(ref_at, pd_at), trrd_at)), pre_at);
      Clk_t win_at = base;
      if (!exempt) win_at = pum_ledger(u, (int64_t)tokens_milli, base, false);
      const Clk_t start = std::max(base, win_at);
      if (start > m_clk) {
        Clk_t at = m_clk;
        auto take = [&](int c, Clk_t t) {
          if (t > m_clk && (t > at || (t == at && c < cause))) { at = t; cause = c; }
        };
        take(PUM_WAIT_REFRESH, ref_at);
        take(PUM_WAIT_PD, pd_at);
        take(PUM_WAIT_PRE, pre_at);
        take(PUM_WAIT_BANK, bank_at);
        take(PUM_WAIT_TRRD, trrd_at);
        take(PUM_WAIT_WINDOW, win_at);
        /* (1.14.19) the debug checks: the variable is read once, not on
         * every failed try; the first few waits of each kind name their
         * state.  Normal runs read none of this. */
        static const bool pum_dbg = std::getenv("PIMID_DEBUG_CHECKS") != nullptr;
        if (pum_dbg && cause == PUM_WAIT_PD && pd_at > m_clk) {
          static int said_pd = 0;
          if (said_pd++ < 6)
            std::fprintf(stderr, "[pumdbg] pd wait clk=%lld wake=%lld txp=%d unit=%d\n",
                         (long long)m_clk, (long long)pd_at, m_pimid_pd_txp, u);
        }
        if (pum_dbg && cause == PUM_WAIT_REFRESH) {
          static int said_ref = 0;
          if (said_ref++ < 6) {
            auto iu = m_pum_ref_busy.find(u);
            const long long ub = (iu == m_pum_ref_busy.end()) ? -1 : (long long)iu->second;
            std::fprintf(stderr, "[pumdbg] refresh wait clk=%lld ref_at=%lld busy_all=%lld busy_unit=%lld nRFC=%lld\n",
                         (long long)m_clk, (long long)ref_at, (long long)m_pum_ref_busy_all, ub, (long long)pum_nrfc());
          }
        }
        cause_at = at;
        return false;
      }
      if (!exempt) {
        pum_ledger(u, (int64_t)tokens_milli, start, true);
        m_pum_last_pum[u] = start;
        if (bg >= 0) m_pum_last_pum_bg[std::make_pair(u, bg)] = start;
        /* the activation enters Ramulator's history for tRRD and tRC but not
         * for the fixed four-activate window: the ledger carries that. */
        m_dram->pimid_pum_timing(act, a, start, false);
      }
      m_pum_seen = true;
      const int64_t nrc = m_dram->pimid_timing("nRC");
      const Clk_t act_until = start + std::max<Clk_t>(dur, nrc > 0 ? nrc : dur);
      m_dram->pimid_pum_hold(a, start + dur, act_until, act);
      pum_note_hold(a, start + dur);
      pum_pd_hold(a, start + dur);
      end = start + dur;
      cause_at = start;
      return true;
    }
    int pimid_pum_window_level() override { return m_dram ? m_dram->pimid_window_level() : -1; }
    void pimid_pum_refresh(uint64_t& cmds, uint64_t& overlaps) const override {
      cmds += s_pum_ref_cmds; overlaps += s_pum_ref_overlap;
    }
    void pimid_pum_gate(uint64_t& window, uint64_t& trrd) const override {
      window += s_pum_act_win; trrd += s_pum_act_trrd;
    }
    /* (1.14.19) the power-down entries a PuM primitive caused and the exits
     * a primitive took (tXP waits). */
    void pimid_pum_pd(uint64_t& entries, uint64_t& exits) const override {
      entries += s_pum_pd_entries; exits += s_pum_pd_exits;
    }
    void pimid_pum_checks(uint64_t& primOverlap, uint64_t& refOverlap,
                          uint64_t& ordOverlap, uint64_t& preClosed,
                          uint64_t& subTimingViol) const override {
      primOverlap += s_pum_prim_overlap; refOverlap += s_pum_ref_overlap;
      ordOverlap += s_pum_ord_overlap; preClosed += s_pum_pre_closed;
      subTimingViol += s_pum_sub_timing_viol;
    }

    bool pimid_ls(const Request& r) const { return m_pimid_ls > 1 && (r.source_id == 1 || r.source_id == 3 || r.source_id == 8); }   // (1.14.27): 8 = a rank's relay
    int ls_chip0(const AddrVec_t& a) const { return (a[m_pimid_rank_lv] / m_pimid_ls) * m_pimid_ls; }
    int ls_stage(int cmd) const {
      const auto& m = m_dram->m_command_meta(cmd);
      return m.is_closing ? 0 : m.is_opening ? 1 : 2;
    }
    /* the rank-wide command the lock-step request r needs next: the least advanced chip's prerequisite command
     * (closing < opening < column); m_ls_sel marks the chips that take it */
    int ls_group_cmd(const Request& r) {
      const int c0 = ls_chip0(r.addr_vec);
      int g = -1, gs = 3;
      for (int c = 0; c < m_pimid_ls; c++) {
        m_ls_a[c] = r.addr_vec; m_ls_a[c][m_pimid_rank_lv] = c0 + c;
        const int cmd = m_dram->get_preq_command(r.final_command, m_ls_a[c]);
        m_ls_sel[c] = (uint8_t)cmd;   // provisional: the chip's own command (fits: command ids are small)
        const int st = ls_stage(cmd);
        if (st < gs) { gs = st; g = cmd; }
      }
      for (int c = 0; c < m_pimid_ls; c++) m_ls_sel[c] = ((int)m_ls_sel[c] == g) ? 1 : 0;
      return g;
    }
    bool ls_ready(int cmd) {
      for (int c = 0; c < m_pimid_ls; c++) if (m_ls_sel[c] && !pimid_ready(cmd, m_ls_a[c])) return false;
      return true;
    }
    bool ls_pd_ok() const {
      for (int c = 0; c < m_pimid_ls; c++) if (m_ls_sel[c] && !pd_ok(m_ls_a[c])) return false;
      return true;
    }
    template <class Keys> bool ls_taken(const Keys& used) const {
      for (int c = 0; c < m_pimid_ls; c++) {
        if (!m_ls_sel[c]) continue;
        for (const auto& k : used) if (pimid_same_bank(k, m_ls_a[c])) return true;
      }
      return false;
    }
    /* a closing command at a would close a row a request in the active buffer is opening (a lock-step request
     * there holds the same bank of every chip of its rank) */
    bool pimid_close_blocked(const AddrVec_t& a, const Request* self = nullptr) {
      for (auto e = m_active_buffer.begin(); e != m_active_buffer.end(); ++e) {
        if (&(*e) == self) continue;
        if (pimid_ls(*e) && a[m_pimid_rank_lv] >= 0) {
          m_ls_tmp = e->addr_vec; m_ls_tmp[m_pimid_rank_lv] = ls_chip0(e->addr_vec) + a[m_pimid_rank_lv] % m_pimid_ls;
          if (pimid_same_bank(m_ls_tmp, a)) return true;
        } else if (pimid_same_bank(e->addr_vec, a)) return true;
      }
      return false;
    }
    bool ls_close_blocked(const Request* self) {
      for (int c = 0; c < m_pimid_ls; c++) if (m_ls_sel[c] && pimid_close_blocked(m_ls_a[c], self)) return true;
      return false;
    }
    /* PIMID (1.14.27): a closing maintenance command of one rank (the precharge-all before its refresh) against the LOCK-STEP host
     * requests of the active buffer. Such a request needs its row open on every chip of the rank at once. Since 1.14.26 each
     * chip's refresh is its own, so the precharge-all of one chip could close the row while the request was still opening
     * another chip's, in turns and without end: no read finished, no refresh started, and the maintenance queue overflowed.
     * The request keeps its chips; a waiting refresh lets no new request into the rank, so the refresh follows at once. */
    bool ls_active_holds(const AddrVec_t& a) {
      if (m_pimid_ls <= 1 || m_pimid_rank_lv < 0 || a[m_pimid_rank_lv] < 0) return false;
      for (auto e = m_active_buffer.begin(); e != m_active_buffer.end(); ++e) {
        if (!pimid_ls(*e)) continue;
        m_ls_tmp = e->addr_vec; m_ls_tmp[m_pimid_rank_lv] = ls_chip0(e->addr_vec) + a[m_pimid_rank_lv] % m_pimid_ls;
        if (pimid_same_bank(m_ls_tmp, a)) return true;
      }
      return false;
    }
    /* (1.14.27): what refreshes and requests cost each other: refreshes, the sum and the longest of their waits in the queue,
     * times a precharge-all was held back; then rows a refresh's precharge closed under a request of the active buffer, and the
     * clocks from there to that request's column command, for lock-step host requests, other host requests and PE requests */
    std::array<uint64_t, 10> s_rf = {};
    void rf_before_issue(const Request& r, bool maintenance) {
      const auto& meta = m_dram->m_command_meta(r.command);
      if (maintenance) {
        if (meta.is_refreshing) {
          if (r.arrive >= 0) { const uint64_t w = (uint64_t)(m_clk - r.arrive); s_rf[0]++; s_rf[1] += w; if (w > s_rf[2]) s_rf[2] = w; }
        } else if (meta.is_closing && r.addr_vec[m_bank_addr_idx] == -1) {
          for (auto e = m_active_buffer.begin(); e != m_active_buffer.end(); ++e) {
            const bool ls = pimid_ls(*e);
            if (ls && r.addr_vec[m_pimid_rank_lv] >= 0) {
              m_ls_tmp = e->addr_vec; m_ls_tmp[m_pimid_rank_lv] = ls_chip0(e->addr_vec) + r.addr_vec[m_pimid_rank_lv] % m_pimid_ls;
              if (!pimid_same_bank(m_ls_tmp, r.addr_vec)) continue;
            } else if (!pimid_same_bank(e->addr_vec, r.addr_vec)) continue;
            s_rf[ls ? 4 : pimid_is_host(*e) ? 6 : 8]++;
            if (e->pimid_rf_at < 0) e->pimid_rf_at = m_clk;
          }
        }
      } else if (r.pimid_rf_at >= 0 && r.command == r.final_command) {
        s_rf[pimid_ls(r) ? 5 : pimid_is_host(r) ? 7 : 9] += (uint64_t)(m_clk - r.pimid_rf_at);
      }
    }
    void pimid_refresh_totals(std::array<uint64_t, 10>& v) const override { for (int i = 0; i < 10; i++) if (i == 2) v[i] = std::max(v[i], s_rf[i]); else v[i] += s_rf[i]; }
    void pimid_count_act(int source_id, bool shadow) {   /* PIMID 1.12.18: a chip ACT of the host (1/3) past chip 0 is a "shadow" ACT */
      if (source_id == 8) { s_pimid_activates++; s_rl_acts++; return; }   // (1.14.27): a relay's, on every chip it drives
      const int sid_ = pimid_sid(source_id);
      s_pimid_activates++; if (shadow || source_id >= 4) s_pimid_shadow_acts++;
      if (sid_ == 1) s_pimid_src_acts++;
      if (sid_ >= 2) { s_pimid_out_acts++; if (sid_ == 3) s_pimid_out_hacts++; }   /* PIMID 1.12.18: 2/3 = outside the ROI */
    }
    /* PIMID 1.12.20: PRECHARGE POWER-DOWN in the replayed controller. A power-down unit (the rank -- with the
     * per-chip split, one chip -- or the whole channel on a standard without a rank level: HBM, GDDR6) with no
     * request queued and no command for pimid_pd_idle_clocks memory clocks enters power-down (CKE low). The first
     * request or refresh that needs it wakes it, and no command may issue to it for pimid_pd_txp_clocks (tXP)
     * after the wake: the exit latency the access pays. The unit-cycles spent in power-down are counted for the
     * energy model, which credits them at IDD2P instead of the standby current (one measurement for timing and
     * energy). Off unless the replay sets pimid_power_down. */
    bool m_pimid_pd = false;
    int m_pimid_pd_idle = 64, m_pimid_pd_txp = 0, m_pimid_pd_level = 0, m_pimid_pd_txp_nck = 0;
    double m_pimid_pd_txp_ns = 0.0;
    std::vector<int> m_pimid_pd_radix;
    std::vector<uint8_t> m_pd_in, m_pd_busy;
    std::vector<Clk_t> m_pd_since, m_pd_last, m_pd_wake;
    uint64_t s_pimid_pd_cycles = 0, s_pimid_pd_exits = 0;
    int pd_unit(const AddrVec_t& a) const {
      if (m_pimid_pd_level <= 0) return 0;
      int u = 0;
      for (int l = 1; l <= m_pimid_pd_level; l++) { if (a[l] < 0) return -1; u = u * m_pimid_pd_radix[l - 1] + a[l]; }
      return u;
    }
    bool pd_ok(const AddrVec_t& a) const {
      if (!m_pimid_pd) return true;
      const int u = pd_unit(a);
      if (u >= 0) return !m_pd_in[u] && m_clk >= m_pd_wake[u];
      for (size_t i = 0; i < m_pd_in.size(); i++) if (m_pd_in[i] || m_clk < m_pd_wake[i]) return false;
      return true;
    }
    bool pimid_ready(int cmd, const AddrVec_t& a) {
      /* (1.14.19) an ordinary ACT the shared PuM activation ledger cannot take
       * (or that the part's tRRD spaces from a PuM start) waits here, inside
       * its controller queue: the scheduler simply does not pick it, so no
       * other bank or request is held behind it. */
      if (m_dram->m_command_meta(cmd).is_opening) {
        int gc = 0;
        const Clk_t g = pum_gate_act(a, &gc);
        if (g > m_clk) {
          if (gc == 1) s_pum_act_win++;
          else if (gc == 2) s_pum_act_trrd++;
          return false;
        }
      }
      /* (1.14.19) a refresh may not issue while a PuM primitive holds one of
       * the banks it covers; the scheduler leaves it queued. */
      if (m_dram->m_command_meta(cmd).is_refreshing && pum_any_held(a)) return false;
      /* (1.14.19) parallel: no ordinary command reaches a subarray a primitive
       * holds.  A bank-scoped command with no row (precharge-all) is held by
       * any held subarray of the bank. */
      if (m_pum_parallel && !m_dram->m_command_meta(cmd).is_refreshing && pum_sub_held(a)) return false;
      return pd_ok(a) && m_dram->check_ready(cmd, a);
    }
    void pd_mark(const AddrVec_t& a, std::vector<uint8_t>& v) {
      const int u = pd_unit(a);
      if (u >= 0) v[u] = 1; else std::fill(v.begin(), v.end(), 1);
    }
    void pd_issued(const AddrVec_t& a) {
      if (!m_pimid_pd) return;
      const int u = pd_unit(a);
      if (u >= 0) m_pd_last[u] = m_clk; else std::fill(m_pd_last.begin(), m_pd_last.end(), m_clk);
    }
    void pd_tick() {
      if (!m_pimid_pd) return;
      std::fill(m_pd_busy.begin(), m_pd_busy.end(), 0);
      /* PIMID (1.12.127): a mark only ever sets a unit busy, so the scan stops once every unit is (host speed; same marks) */
      size_t nbusy = 0;
      const size_t nu = m_pd_busy.size();
      for (ReqBuffer* b : {&m_read_buffer, &m_write_buffer, &m_active_buffer, &m_priority_buffer}) {
        for (auto it = b->begin(); it != b->end() && nbusy < nu; ++it) {
          const int u = pd_unit(it->addr_vec);
          if (u >= 0 && pimid_ls(*it)) {   // PIMID (1.12.151): a lock-step host request keeps every chip of its rank awake
            m_ls_tmp = it->addr_vec;
            const int c0 = ls_chip0(it->addr_vec);
            for (int c = 0; c < m_pimid_ls; c++) {
              m_ls_tmp[m_pimid_rank_lv] = c0 + c;
              const int uc = pd_unit(m_ls_tmp);
              if (uc >= 0 && !m_pd_busy[uc]) { m_pd_busy[uc] = 1; nbusy++; }
            }
          }
          else if (u >= 0) { if (!m_pd_busy[u]) { m_pd_busy[u] = 1; nbusy++; } }
          else { std::fill(m_pd_busy.begin(), m_pd_busy.end(), 1); nbusy = nu; }
        }
        if (nbusy >= nu) break;
      }
      for (size_t u = 0; u < m_pd_in.size(); u++) {
        if (m_pd_busy[u]) {
          if (m_pd_in[u]) { m_pd_in[u] = 0; s_pimid_pd_cycles += (uint64_t)(m_clk - m_pd_since[u]); s_pimid_pd_exits++; m_pd_wake[u] = m_clk + m_pimid_pd_txp; }
          m_pd_last[u] = m_clk;
        } else if (!m_pd_in[u]) {
          /* (1.14.19) The idle timer starts at a primitive's END, not at its
           * start: m_pd_pum_free is the end of the primitive that last held
           * the unit.  With the start as the reference, a part whose idle
           * threshold is shorter than one primitive entered power-down at
           * every primitive's end and the following primitive of the same
           * operation paid tXP. */
          const Clk_t last = (u < m_pd_pum_free.size())
                                 ? std::max(m_pd_last[u], m_pd_pum_free[u]) : m_pd_last[u];
          if (m_clk >= last && m_clk - last >= m_pimid_pd_idle) {
            m_pd_in[u] = 1; m_pd_since[u] = m_clk;
            if (u < m_pd_pum_touched.size() && m_pd_pum_touched[u]) {
              /* (1.14.19) count it when the idle interval that expired is the
               * one that started at the primitive's end, not an ordinary
               * access's later idle */
              if (u < m_pd_pum_free.size() && m_pd_pum_free[u] >= m_pd_last[u]) s_pum_pd_entries++;
              m_pd_pum_touched[u] = 0;
            }
          }
        }
      }
    }
    static int pimid_sid(int s) { return (s >= 4) ? s - 3 : s; }
    bool pimid_ca_host(const Request& r) const { return m_pimid_host_ca && (r.source_id == 1 || r.source_id == 3); }

    size_t s_row_hits = 0;
    size_t s_row_misses = 0;
    size_t s_row_conflicts = 0;
    size_t s_read_row_hits = 0;
    size_t s_read_row_misses = 0;
    size_t s_read_row_conflicts = 0;
    size_t s_write_row_hits = 0;
    size_t s_write_row_misses = 0;
    size_t s_write_row_conflicts = 0;

    size_t m_num_cores = 0;
    std::vector<size_t> s_read_row_hits_per_core;
    std::vector<size_t> s_read_row_misses_per_core;
    std::vector<size_t> s_read_row_conflicts_per_core;

    size_t s_num_read_reqs = 0;
    size_t s_num_write_reqs = 0;
    size_t s_num_other_reqs = 0;
    size_t s_queue_len = 0;
    size_t s_read_queue_len = 0;
    size_t s_write_queue_len = 0;
    size_t s_priority_queue_len = 0;
    float s_queue_len_avg = 0;
    float s_read_queue_len_avg = 0;
    float s_write_queue_len_avg = 0;
    float s_priority_queue_len_avg = 0;

    size_t s_read_latency = 0;
    float s_avg_read_latency = 0;


  public:
    void init() override {
      m_wr_low_watermark =  param<float>("wr_low_watermark").desc("Threshold for switching back to read mode.").default_val(0.2f);
      m_wr_high_watermark = param<float>("wr_high_watermark").desc("Threshold for switching to write mode.").default_val(0.8f);
      m_ref_holds_rank = param<bool>("pimid_refresh_holds_rank").desc("PIMID (1.14.27): a refresh that waits holds the requests of its own rank only.").default_val(false);
      m_pimid_hdb = param<bool>("pimid_host_data_bus").desc("PIMID (1.12.169): host column commands obey the shared data bus (bank-parallel mode).").default_val(false);
      m_hdb_cmds_csv = param<std::string>("pimid_host_data_bus_cmds").desc("PIMID (1.14.22): the standard's column commands the host data bus carries (comma-joined).").default_val(std::string("RD,WR,RDA,WRA"));
      m_hdb_burst_name = param<std::string>("pimid_host_data_bus_burst").desc("PIMID (1.14.22): the timing of one data burst in the standard's table (the part record's network.burst_timing).").default_val(std::string("nBL"));
      m_hdb_wq_limit = param<int>("pimid_host_write_queue").desc("PIMID (1.14.26): host write queue cap when host data bus is on (0: share write buffer).").default_val(0);
      m_hdb_drain_writes = param<int>("pimid_host_drain_writes").desc("PIMID (1.14.26): max host writes per drain turn before returning to reads if reads wait (0: no limit).").default_val(0);
      m_hdb_drain_reads = param<int>("pimid_host_drain_reads").desc("PIMID (1.14.26): max host reads per turn before draining writes above high mark (0: no limit).").default_val(0);
      if (m_hdb_wq_limit < 0) m_hdb_wq_limit = 0;
      if (m_hdb_drain_writes < 0) m_hdb_drain_writes = 0;
      if (m_hdb_drain_reads < 0) m_hdb_drain_reads = 0;
      m_hdb_bypass_limit = param<int>("pimid_host_bypass_limit").desc("PIMID (1.14.26): max PE column cmds per chip in a group while a host request waits (-1: none).").default_val(-1);
      m_pimid_colprobe = param<bool>("pimid_col_probe").desc("PIMID (1.14.22): record the spacing of the PE column commands of each bank and each rank (a bound check; no timing change).").default_val(false);
      m_pimid_bank_parallel = param<bool>("pimid_bank_parallel").desc("PIMID: one command per bank per cycle, no shared bus (processing elements below the channel tier).").default_val(false);

      m_pimid_pd = param<bool>("pimid_power_down").desc("PIMID 1.12.20: precharge power-down after an idle timer, tXP exit.").default_val(false);
      m_pimid_pd_idle = param<int>("pimid_pd_idle_clocks").desc("PIMID 1.12.20: memory clocks idle before power-down entry.").default_val(64);
      m_pimid_pd_txp = param<int>("pimid_pd_txp_clocks").desc("PIMID 1.12.20: power-down exit time tXP, memory clocks (0: from the ns/nCK pair).").default_val(0);
      m_pimid_pd_txp_ns = param<double>("pimid_pd_txp_ns").desc("PIMID 1.12.20: tXP, ns part of max(nCK, ns).").default_val(0.0);
      m_pimid_pd_txp_nck = param<int>("pimid_pd_txp_nck").desc("PIMID 1.12.20: tXP, nCK part of max(nCK, ns).").default_val(0);
      m_pimid_pum_cell = param<bool>("pimid_pum_cell").desc("PIMID (1.14.19): the cell selected the PuM command model; its ordinary ACTs fill the activation ledger from the start.").default_val(false);
      m_pum_parallel = param<bool>("pimid_pum_parallel").desc("PIMID (1.14.19): pim.pe.pum.subarrays: parallel -- the subarray is the unit of PuM occupancy.").default_val(false);
      m_pum_subarrays = param<int>("pimid_pum_subarrays").desc("PIMID (1.14.19): the part's subarrays per bank (the structural L0 count).").default_val(1);
      m_pimid_host_ca = param<bool>("pimid_host_ca_bus").desc("PIMID 1.12.18: host commands obey the DIMM CA bus.").default_val(false);
      m_rl_on = param<bool>("pimid_rank_relay").desc("PIMID (1.14.27): a relay in each rank's buffer chip uses the rank's data wires (source_id 8).").default_val(false);
      m_pimid_ls = param<int>("pimid_lockstep_chips").desc("PIMID (1.12.151): chips of a rank a host request (source_id 1/3) drives in lock step (1: none).").default_val(1);
      m_scheduler = create_child_ifce<IScheduler>();
      m_refresh = create_child_ifce<IRefreshManager>();    
      m_rowpolicy = create_child_ifce<IRowPolicy>();    

      if (m_config["plugins"]) {
        YAML::Node plugin_configs = m_config["plugins"];
        for (YAML::iterator it = plugin_configs.begin(); it != plugin_configs.end(); ++it) {
          m_plugins.push_back(create_child_ifce<IControllerPlugin>(*it));
        }
      }
    };

    void setup(IFrontEnd* frontend, IMemorySystem* memory_system) override {
      m_dram = memory_system->get_ifce<IDRAM>();
      m_bank_addr_idx = m_dram->m_levels("bank");
      /* (1.14.19) subarray-parallel occupancy: the part's rows per bank and
       * subarray count give the subarray boundary the replay uses. */
      if (m_pum_parallel) {
        if (!m_dram->m_levels.contains("row"))
          throw std::runtime_error("pim.pe.pum.subarrays: parallel needs a DRAM with a row level");
        m_pum_row_level = m_dram->m_levels("row");
        if (m_pum_subarrays < 1) m_pum_subarrays = 1;
        const int rows = m_dram->m_organization.count[m_pum_row_level];
        if (rows <= 0 || rows % m_pum_subarrays != 0)
          throw std::runtime_error("pim.pe.pum.subarrays: the part's rows per bank must divide its subarray count");
        m_pum_sub_rows = rows / m_pum_subarrays;
      }
      m_priority_buffer.max_size = 512*3 + 32;
      /* (1.14.19) the refresh command the primitive/gate checks and the
       * bank-parallel scheduler's flat-bank table the hold map uses */
      if (m_dram->m_requests.contains("all-bank-refresh"))
        m_pum_ref_cmd = m_dram->m_request_translations(m_dram->m_requests("all-bank-refresh"));
      if (m_pimid_bank_parallel) {
        /* every bank has its own requester: the buffers hold one default-sized
         * queue per bank rather than one per channel */
        m_pimid_banks_per_channel = 1;
        for (int l = 1; l <= m_bank_addr_idx; l++)
          m_pimid_banks_per_channel *= std::max(1, m_dram->m_organization.count[l]);
        m_read_buffer.max_size   *= m_pimid_banks_per_channel;
        m_write_buffer.max_size  *= m_pimid_banks_per_channel;
        m_active_buffer.max_size *= m_pimid_banks_per_channel;
      }

      if (m_pimid_ls > 1) {   /* PIMID (1.12.151): lock-step host requests need the rank level (the chips are its ranks) */
        if (!m_dram->m_levels.contains("rank") || m_dram->m_organization.count[m_dram->m_levels("rank")] % m_pimid_ls != 0)
          throw std::runtime_error("pimid_lockstep_chips: the DRAM has no rank level holding whole groups of lock-step chips");
        m_pimid_rank_lv = m_dram->m_levels("rank");
        m_ls_a.assign(m_pimid_ls, AddrVec_t());
        m_ls_sel.assign(m_pimid_ls, 0);
        m_pimid_lockstep_chips = m_pimid_ls;
      } else m_pimid_ls = 1;
      if (m_pimid_hdb) {   /* PIMID (1.12.169): the host data bus -- one burst of nBL clocks per host column command */
        if (!m_pimid_bank_parallel || !m_dram->m_timings.contains(m_hdb_burst_name))
          throw std::runtime_error("pimid_host_data_bus: needs the bank-parallel controller and the burst timing " + m_hdb_burst_name + " in the DRAM's table");
        m_hdb_burst = m_dram->m_timing_vals(m_hdb_burst_name);   // (1.14.22): the record's burst timing (was fixed to nBL)
        m_hdb_col.assign(m_dram->m_commands.size(), 0);
        {   /* (1.14.22): the column commands the replay names (the part record's bank_parallel.column_commands); were fixed to RD, WR, RDA, WRA */
          std::stringstream ss(m_hdb_cmds_csv); std::string n; int found = 0;
          while (std::getline(ss, n, ',')) {
            if (n.empty()) continue;
            if (!m_dram->m_commands.contains(n)) throw std::runtime_error("pimid_host_data_bus: the DRAM has no command " + n);
            m_hdb_col[m_dram->m_commands(n)] = 1; found++;
          }
          if (!found) throw std::runtime_error("pimid_host_data_bus: no column command named");
        }
        const int ncmd = (int)m_dram->m_commands.size();
        m_hdb_cons.assign(ncmd, {});
        m_hdb_radix.assign(m_bank_addr_idx + 1, 1);
        for (int l = 1; l <= m_bank_addr_idx; l++) {
          int c = std::max(1, m_dram->m_organization.count[l]);
          if (l == m_pimid_rank_lv && m_pimid_ls > 1) c /= m_pimid_ls;
          m_hdb_radix[l] = std::max(1, c);
        }
        m_hdb_last.assign(m_bank_addr_idx, std::vector<std::vector<Clk_t>>(ncmd));
        for (int l = 0; l < m_bank_addr_idx && l < (int)m_dram->m_timing_cons.size(); l++) {
          int nodes = 1;
          for (int k = 1; k <= l; k++) nodes *= m_hdb_radix[k];
          for (int pc = 0; pc < ncmd && pc < (int)m_dram->m_timing_cons[l].size(); pc++) {
            if (!m_hdb_col[pc]) continue;
            for (const auto& t : m_dram->m_timing_cons[l][pc]) {
              if (!m_hdb_col[t.cmd]) continue;
              m_hdb_cons[t.cmd].push_back(HdbCons{l, pc, t.val, t.sibling});
              m_hdb_last[l][pc].assign(nodes, (Clk_t)-1000000);
              if (l > m_hdb_top) m_hdb_top = l;
            }
          }
        }
        /* (1.14.22): the bus unit. The data bus is held by the nodes of the shallowest level whose table states the burst
         * occupancy of a column command after the same command (read after read: nBL; DDR3, DDR4, DDR5, GDDR6 the channel,
         * HBM the pseudo-channel, which has pins of its own). Every unit takes the next host burst when its own bus is free. */
        m_hdb_buslv = 0;
        for (int l = 0; l < m_bank_addr_idx && l < (int)m_dram->m_timing_cons.size(); l++) {
          bool hit = false;
          for (int pc = 0; pc < ncmd && pc < (int)m_dram->m_timing_cons[l].size() && !hit; pc++) {
            if (!m_hdb_col[pc]) continue;
            for (const auto& t : m_dram->m_timing_cons[l][pc])
              if (t.cmd == pc && !t.sibling && t.window <= 1 && t.val == m_hdb_burst) { hit = true; break; }
          }
          if (hit) { m_hdb_buslv = l; break; }
        }
        { int nodes = 1; for (int k = 1; k <= m_hdb_buslv; k++) nodes *= m_hdb_radix[k]; m_hdb_freeu.assign((size_t)nodes, (Clk_t)0); }
        if (m_pimid_ls > 1 && m_hdb_bypass_limit >= 0) {   // (1.14.26): per-group PE bypass limit
          m_hdb_bp_on = true;
          m_bp_groups = 1;
          for (int l = 1; l <= m_bank_addr_idx; l++) m_bp_groups *= m_hdb_radix[l];
          m_bp_wait.assign((size_t)m_bp_groups, std::array<int, 3>{0, 0, 0});
          m_bp_counts.assign((size_t)m_bp_groups * (size_t)m_pimid_ls, 0);
          m_bp_max.assign((size_t)m_bp_groups, 0);
          m_bp_rl.assign((size_t)m_bp_groups, 0);
          m_bp_hold_since.assign((size_t)m_bp_groups, (Clk_t)-1);
        }
      }
      if (m_rl_on) {   /* (1.14.27): the relays */
        if (!m_pimid_hdb || m_pimid_ls <= 1 || !m_dram->m_commands.contains("RD"))
          throw std::runtime_error("pimid_rank_relay: needs the host data bus and lock-step chips (a bank-level placement with per-chip banks)");
        m_rl_rd = m_dram->m_commands("RD");
        m_rl_last = m_hdb_last;
        int ranks = 1; for (int k = 1; k <= m_pimid_rank_lv; k++) ranks *= m_hdb_radix[k];
        m_rl_hw.assign((size_t)ranks, std::array<int, 3>{0, 0, 0});
        { int nb = 1; for (int l = 1; l <= m_bank_addr_idx; l++) nb *= m_hdb_radix[l]; m_rl_hb.assign((size_t)nb, std::array<int, 3>{0, 0, 0}); }
        m_rl_st.resize((size_t)ranks);
      }
      if (m_pimid_colprobe) {   /* (1.14.22): the PE column-command spacing probe: the bank and the rank (chip) of each column command */
        const int ncmd = (int)m_dram->m_commands.size();
        m_cp_col.assign(ncmd, 0);
        std::stringstream ss(m_hdb_cmds_csv); std::string n;
        while (std::getline(ss, n, ',')) if (!n.empty() && m_dram->m_commands.contains(n)) m_cp_col[m_dram->m_commands(n)] = 1;
        /* the second unit: the rank (a DDR chip is a rank), else the pseudo-channel, else the channel */
        m_cp_rank_lv = m_dram->m_levels.contains("rank") ? m_dram->m_levels("rank")
                     : m_dram->m_levels.contains("pseudochannel") ? m_dram->m_levels("pseudochannel") : 0;
        m_cp_radix.clear(); size_t nb = 1, nr = 1;
        for (int l = 0; l <= m_bank_addr_idx; l++) {
          const int c = std::max(1, m_dram->m_organization.count[l]);
          m_cp_radix.push_back(c); nb *= (size_t)c;
          if (l <= m_cp_rank_lv) nr *= (size_t)c;
        }
        m_cp_bank.assign(nb, CpUnit()); m_cp_rank.assign(nr, CpUnit());
      }
      if (m_pimid_host_ca) {   /* PIMID 1.12.18: CA occupancy per command, from the still-unfiltered channel level */
        const int ncmd = (int)m_dram->m_commands.size();
        /* 1.12.18: the opening command by name, checked (LPDDR5 splits it into ACT-1/ACT-2); without one every
         * command keeps the 1-cycle default CA occupancy */
        const int act = m_dram->m_commands.contains("ACT") ? m_dram->m_commands("ACT")
                      : m_dram->m_commands.contains("ACT-1") ? m_dram->m_commands("ACT-1") : -1;
        m_pimid_ca_occ.assign(ncmd, 1);
        if (!m_dram->m_timing_cons.empty())
          for (int pc = 0; pc < ncmd && pc < (int)m_dram->m_timing_cons[0].size(); pc++)
            for (const auto& t : m_dram->m_timing_cons[0][pc])
              if (t.cmd == act && t.val > m_pimid_ca_occ[pc]) m_pimid_ca_occ[pc] = t.val;
      }
      if (m_pimid_pd) {   /* PIMID 1.12.20: the power-down unit is the rank where the standard has one, else the channel */
        m_pimid_pd_level = m_dram->m_levels.contains("rank") ? m_dram->m_levels("rank") : 0;
        int nu = 1;
        for (int l = 1; l <= m_pimid_pd_level; l++) { const int c = std::max(1, m_dram->m_organization.count[l]); m_pimid_pd_radix.push_back(c); nu *= c; }
        m_pd_in.assign(nu, 0); m_pd_busy.assign(nu, 0); m_pd_since.assign(nu, 0); m_pd_last.assign(nu, 0); m_pd_wake.assign(nu, 0);
        m_pd_pum_free.assign(nu, 0);   // (1.14.19) a PuM primitive's occupancy
        m_pd_pum_touched.assign(nu, 0);   // (1.14.19) the unit's latest power-down entry followed a primitive
        if (m_pimid_pd_txp <= 0) {   // tXP = max(nCK, ns) at this standard's own clock
          const int tck_ps = m_dram->m_timings.contains("tCK_ps") ? m_dram->m_timing_vals("tCK_ps") : 0;
          int c = m_pimid_pd_txp_nck;
          if (tck_ps > 0 && m_pimid_pd_txp_ns > 0.0) c = std::max(c, (int)std::ceil(m_pimid_pd_txp_ns * 1000.0 / (double)tck_ps));
          m_pimid_pd_txp = std::max(1, c);
        }
      }
      m_num_cores = frontend->get_num_cores();
      pl_setup();   // (1.14.19): the flat-bank table the PuM hold map uses

      s_read_row_hits_per_core.resize(m_num_cores, 0);
      s_read_row_misses_per_core.resize(m_num_cores, 0);
      s_read_row_conflicts_per_core.resize(m_num_cores, 0);

      register_stat(s_row_hits).name("row_hits_{}", m_channel_id);
      register_stat(s_row_misses).name("row_misses_{}", m_channel_id);
      register_stat(s_row_conflicts).name("row_conflicts_{}", m_channel_id);
      register_stat(s_read_row_hits).name("read_row_hits_{}", m_channel_id);
      register_stat(s_read_row_misses).name("read_row_misses_{}", m_channel_id);
      register_stat(s_read_row_conflicts).name("read_row_conflicts_{}", m_channel_id);
      register_stat(s_write_row_hits).name("write_row_hits_{}", m_channel_id);
      register_stat(s_write_row_misses).name("write_row_misses_{}", m_channel_id);
      register_stat(s_write_row_conflicts).name("write_row_conflicts_{}", m_channel_id);

      for (size_t core_id = 0; core_id < m_num_cores; core_id++) {
        register_stat(s_read_row_hits_per_core[core_id]).name("read_row_hits_core_{}", core_id);
        register_stat(s_read_row_misses_per_core[core_id]).name("read_row_misses_core_{}", core_id);
        register_stat(s_read_row_conflicts_per_core[core_id]).name("read_row_conflicts_core_{}", core_id);
      }

      register_stat(s_num_read_reqs).name("num_read_reqs_{}", m_channel_id);
      register_stat(s_num_write_reqs).name("num_write_reqs_{}", m_channel_id);
      register_stat(s_num_other_reqs).name("num_other_reqs_{}", m_channel_id);
      register_stat(s_queue_len).name("queue_len_{}", m_channel_id);
      register_stat(s_read_queue_len).name("read_queue_len_{}", m_channel_id);
      register_stat(s_write_queue_len).name("write_queue_len_{}", m_channel_id);
      register_stat(s_priority_queue_len).name("priority_queue_len_{}", m_channel_id);
      register_stat(s_queue_len_avg).name("queue_len_avg_{}", m_channel_id);
      register_stat(s_read_queue_len_avg).name("read_queue_len_avg_{}", m_channel_id);
      register_stat(s_write_queue_len_avg).name("write_queue_len_avg_{}", m_channel_id);
      register_stat(s_priority_queue_len_avg).name("priority_queue_len_avg_{}", m_channel_id);

      register_stat(s_read_latency).name("read_latency_{}", m_channel_id);
      register_stat(s_avg_read_latency).name("avg_read_latency_{}", m_channel_id);
    };

    bool send(Request& req) override {
      if (m_pimid_hdb && m_hdb_wq_limit > 0 && pimid_is_host(req) && req.type_id == Request::Type::Write &&
          (m_hdb_hc[1][1] + m_hdb_hc[2][1]) >= m_hdb_wq_limit) {   // (1.14.26): host write queue cap before any counter changes
        s_pimid_host_wr_refused_q++;
        return false;
      }
      req.final_command = m_dram->m_request_translations(req.type_id);

      switch (req.type_id) {
        case Request::Type::Read: {
          s_num_read_reqs++;
          break;
        }
        case Request::Type::Write: {
          s_num_write_reqs++;
          break;
        }
        default: {
          s_num_other_reqs++;
          break;
        }
      }

      // Forward existing write requests to incoming read requests
      if (req.type_id == Request::Type::Read) {
        auto compare_addr = [req](const Request& wreq) {
          return wreq.addr == req.addr;
        };
        (void)compare_addr;
        if (pl_write_has(req.addr)) {   // PIMID (1.12.127): = std::find_if(m_write_buffer, compare_addr) != end, by index
          // The request will depart at the next cycle
          req.depart = m_clk + 1;
          pending.push_back(req);
          return true;
        }
      }

      // Else, enqueue them to corresponding buffer based on request type id
      bool is_success = false;
      req.arrive = m_clk;
      if        (req.type_id == Request::Type::Read) {
        is_success = m_read_buffer.enqueue(req);
      } else if (req.type_id == Request::Type::Write) {
        is_success = m_write_buffer.enqueue(req);
      } else {
        throw std::runtime_error("Invalid request type!");
      }
      if (!is_success) {
        if (!pimid_is_host(req)) {   // (1.14.26)
          if (req.type_id == Request::Type::Read) s_pimid_pe_rd_refused++;
          else if (req.type_id == Request::Type::Write) s_pimid_pe_wr_refused++;
        }
        // We could not enqueue the request
        req.arrive = -1;
        return false;
      }
      pl_on_add(req.type_id == Request::Type::Read ? &m_read_buffer : &m_write_buffer);   // PIMID (1.12.127)

      return true;
    };

    bool priority_send(Request& req) override {
      req.final_command = m_dram->m_request_translations(req.type_id);

      bool is_success = false;
      if (req.arrive < 0) req.arrive = m_clk;   // PIMID (1.14.27): how long maintenance waits
      is_success = m_priority_buffer.enqueue(req);
      return is_success;
    }

    void tick() override {
      m_clk++;

      // Update statistics
      s_queue_len += m_read_buffer.size() + m_write_buffer.size() + m_priority_buffer.size() + pending.size();
      s_read_queue_len += m_read_buffer.size() + pending.size();
      s_write_queue_len += m_write_buffer.size();
      s_priority_queue_len += m_priority_buffer.size();

      // 1. Serve completed reads
      serve_completed_reads();

      m_refresh->tick();
      pd_tick();   // PIMID 1.12.19

      if (m_pimid_bank_parallel) {
        pimid_tick_bank_parallel();
        return;
      }

      // 2. Try to find a request to serve.
      ReqBuffer::iterator req_it;
      ReqBuffer* buffer = nullptr;
      bool request_found = schedule_request(req_it, buffer);
      if (request_found && pimid_ls(*req_it)) {   /* PIMID (1.12.151): a lock-step host request issues one rank-wide command, on
                                                   * every chip that needs it, when all of them are ready */
        req_it->command = ls_group_cmd(*req_it);
        request_found = ls_ready(req_it->command) &&
                        !(m_dram->m_command_meta(req_it->command).is_closing && ls_close_blocked(&(*req_it)));
      }

      // 2.1 Take row policy action
      m_rowpolicy->update(request_found, req_it);

      // 3. Update all plugins
      for (auto plugin : m_plugins) {
        plugin->update(request_found, req_it);
      }

      // 4. Finally, issue the commands to serve the request
      if (request_found && pimid_ls(*req_it)) pimid_issue(req_it, buffer);   // PIMID (1.12.151): the rank-wide issue
      else if (request_found) {
        // If we find a real request to serve
        if (req_it->is_stat_updated == false) {
          update_request_stats(req_it);
        }
        pimid_choose_autoprecharge(req_it);   // PIMID 1.12.18
        rf_before_issue(*req_it, buffer == &m_priority_buffer);   // (1.14.27)
        cp_note(*req_it, req_it->command);   // (1.14.22): the bound probe
        pd_issued(req_it->addr_vec);   // PIMID 1.12.19
        if (m_dram->m_command_meta(req_it->command).is_refreshing) {   // (1.14.19)
          s_pum_ref_cmds++;
          if (pum_any_held(req_it->addr_vec)) s_pum_ref_overlap++;
          pum_ref_note(req_it->command, req_it->addr_vec);
        }
        if (m_pum_parallel && !m_dram->m_command_meta(req_it->command).is_refreshing) {   // (1.14.19)
          if (pum_sub_held(req_it->addr_vec)) s_pum_ord_overlap++;
        }
        if (m_dram->m_command_meta(req_it->command).is_opening) pimid_win_count(req_it->command, req_it->addr_vec, req_it->arrive);   // PIMID (1.12.273)
        pum_issue_dram(req_it->command, req_it->addr_vec, true);
        if (m_dram->m_command_meta(req_it->command).is_opening) pimid_count_act(req_it->source_id, false);   // PIMID 1.12.18; 1.12.18: the host's share

        // If we are issuing the last command, set depart clock cycle and move the request to the pending queue
        if (req_it->command == req_it->final_command) {
          if (req_it->type_id == Request::Type::Read) {
            req_it->depart = m_clk + m_dram->m_read_latency;
            pending.push_back(*req_it);
          } else if (req_it->type_id == Request::Type::Write) {
            /* PIMID 1.11.96: a write COMPLETES when its WR command issues (the data is accepted by the device
             * after nCWL + nBL, which the next command's constraints already enforce). Ramulator2 shipped this branch as a
             * TODO, so an external requester never heard of its writes: the zsim controller held every write event forever
             * and reported zero writes. The callback carries the departure clock like a read's. */
            req_it->depart = m_clk + m_dram->m_read_latency;   /* write data phase: CWL + BL, the same order as the read latency this device reports */
            if (req_it->callback) {
              req_it->callback(*req_it);
            }
          }
          pl_on_remove(buffer, req_it);   // PIMID (1.12.127)
          buffer->remove(req_it);
        } else {
          if (m_dram->m_command_meta(req_it->command).is_opening) {
            if (m_active_buffer.enqueue(*req_it)) {
              pl_on_add(&m_active_buffer);   // PIMID (1.12.127)
              pl_on_remove(buffer, req_it);
              buffer->remove(req_it);
            }
          }
        }

      }

    };


  private:
    /* PIMID 1.12.17: the bank-parallel tick (see m_pimid_bank_parallel). */
    bool pimid_same_bank(const AddrVec_t& a, const AddrVec_t& b) const {
      for (int i = 0; i <= m_bank_addr_idx; i++)
        if (a[i] != b[i] && a[i] != -1 && b[i] != -1) return false;
      return true;
    }

    /* the best READY request of `buf` whose bank has not issued this cycle:
     * row hits first, then the oldest (FR-FCFS per bank); a closing command
     * that would close a row a request in the active buffer is opening is
     * skipped, as schedule_request does */
    /* PIMID (1.12.140): a list of bank addresses that keeps its storage between cycles (the used and blocked lists of
     * pimid_tick_bank_parallel were vectors of vectors built and freed every cycle and every pick) */
    struct PlKeys {
      std::vector<AddrVec_t> v; size_t n = 0;
      void clear() { n = 0; }
      void push(const AddrVec_t& a) { if (n < v.size()) v[n] = a; else v.push_back(a); n++; }
      const AddrVec_t* begin() const { return v.data(); }
      const AddrVec_t* end() const { return v.data() + n; }
    };
    PlKeys m_pl_used, m_pl_blocked, m_pl_rankwait;
    AddrVec_t m_pl_key;
    bool pimid_best(ReqBuffer& buf, const PlKeys& used, ReqBuffer::iterator& out) {
      ReqBuffer::iterator cand = buf.end();
      bool cand_hit = false;
      for (auto it = buf.begin(); it != buf.end(); ++it) {
        if (pimid_ls(*it)) {   /* PIMID (1.12.151): a lock-step host request: its rank-wide command on every chip that needs it */
          it->command = ls_group_cmd(*it);
          if (ls_taken(used)) continue;
          if (!ls_ready(it->command)) continue;
          if (hdb_blocks(*it, it->command)) continue;   // PIMID (1.12.169): the host data bus
          if (hdb_dir_blocked(*it, &buf == &m_active_buffer)) continue;   // PIMID (1.12.173): the host write drain
          if (pimid_ca_host(*it) && m_clk < m_pimid_ca_free) { s_pimid_ca_waits++; continue; }
          if (&buf != &m_active_buffer && m_dram->m_command_meta(it->command).is_closing && ls_close_blocked(&(*it))) continue;
        } else {
        bool taken = false;
        for (const auto& k : used) if (pimid_same_bank(k, it->addr_vec)) { taken = true; break; }
        if (taken) continue;
        if (&buf != &m_active_buffer && hdb_bp_blocks(*it)) { s_pimid_bp_holds++; continue; }   // (1.14.26): bypass limit
        it->command = m_dram->get_preq_command(it->final_command, it->addr_vec);
        if (!pimid_ready(it->command, it->addr_vec)) continue;
        if (hdb_blocks(*it, it->command)) continue;   // PIMID (1.12.169): the host data bus
        if (hdb_dir_blocked(*it, &buf == &m_active_buffer)) continue;   // PIMID (1.12.173): the host write drain
        if (pimid_ca_host(*it) && m_clk < m_pimid_ca_free) { s_pimid_ca_waits++; continue; }   // PIMID 1.12.18: the DIMM CA bus is busy
        if (&buf != &m_active_buffer && m_dram->m_command_meta(it->command).is_closing && pimid_close_blocked(it->addr_vec)) continue;   // (1.12.151): a lock-step entry holds its bank on every chip
        }
        const bool hit = (it->command == it->final_command);
        if (cand == buf.end() || (hit && !cand_hit) || (hit == cand_hit && it->arrive < cand->arrive)) {
          cand = it;
          cand_hit = hit;
        }
      }
      if (cand == buf.end()) return false;
      out = cand;
      return true;
    }

    /* PIMID (1.12.127): host speed of the bank-parallel controller. With the host's requests replayed through it (1.12.18)
     * a 16-core host baseline kept ~470 writes and ~30 reads queued, and every pick re-evaluated each queued request
     * (pimid_best: prerequisite command + readiness), several picks per DRAM cycle; the auto-precharge choice and the
     * read-after-write forwarding scanned the queues once per command and per read. Those scans were ~85% of the
     * run's host time. The rules are unchanged; three indexes find the same answers without the scans:
     *  1. Read/write scheduling (pl_best). A request's prerequisite command depends only on its bank's state, which
     *     changes only when a command is issued to that bank (or to its rank or channel: then every bank), or when
     *     a refresh ends (a DRAM future action). Ready clocks only grow, so a request whose command is not ready
     *     cannot become ready before the largest ready clock on its path (DRAM::pimid_ready_at) unless its bank's
     *     state changes. Such a request is set aside ("dormant") until that clock or until its bank changes; the
     *     scan of pimid_best would have passed over it with no effect (no pick, no counter). Every other request is
     *     evaluated exactly as pimid_best does; the pick is the same (row hit first, then the oldest arrival, then
     *     queue order) and so is the CA-bus wait counter. A DRAM standard without pimid_ready_at keeps pimid_best.
     *     Of the read and write queues only the one that can win is evaluated (see the call).
     *  2. pimid_pending_hit over the read, write and active queues = a count of queued requests per row.
     *  3. Read-after-write forwarding = a count of queued writes per address. */
    struct PlSlot { ReqBuffer::iterator it; uint64_t seq = 0; int cmd = -1; Clk_t nb = 0; int bank = -1; uint32_t ver = 0;
                    uint32_t ep = 0; Clk_t inHeap = -1; bool cached = false, dead = false, active = false, ls = false; };
    struct PlBuf {
      std::vector<PlSlot> S;
      std::vector<int> act;
      std::vector<std::vector<int>> wheel;   // dormant requests by their clock, one bucket per clock mod kPlWheel
      std::priority_queue<std::pair<Clk_t, int>, std::vector<std::pair<Clk_t, int>>, std::greater<std::pair<Clk_t, int>>> far;   // kPlWheel or more ahead
      std::vector<std::vector<int>> byBank;
      size_t live = 0, dead = 0;
      size_t waiting = 0;   // entries in the wheel
      uint64_t seq = 0;
      int lastPick = -1;
    };
    PlBuf m_pb[2];
    static const int kPlWheel = 1024;
    void pl_wait(PlBuf& P, Clk_t nb, int id) {   // id is dormant until nb (> m_clk)
      if (P.wheel.empty()) P.wheel.resize(kPlWheel);
      if (nb - m_clk < kPlWheel) { P.wheel[(size_t)(nb & (kPlWheel - 1))].push_back(id); P.waiting++; } else P.far.push({nb, id});
    }
    void pl_due(PlBuf& P, Clk_t t, int id) {   // a wait for clock t is due
      if (id >= (int)P.S.size()) return;
      PlSlot& s = P.S[id];
      if (s.inHeap == t) s.inHeap = -1;
      if (!s.dead && !s.active && s.nb == t) pl_activate(P, id);
    }
    std::vector<uint32_t> m_pl_bank_ver;
    std::vector<int> m_pl_bank_radix, m_pl_row_radix;
    int m_pl_row_lv = -1;
    int m_pl_rank_stride = 0;   // PIMID (1.12.151): flat-bank distance between two chips (ranks) of a lock-step group
    /* PIMID (1.12.151): the flat bank of chip c of a lock-step slot (s.bank: the bank of the slot's own address) */
    int pl_chip_bank(const PlSlot& s, int c) const { return s.bank + (c - s.it->addr_vec[m_pimid_rank_lv] % m_pimid_ls) * m_pl_rank_stride; }
    uint32_t pl_ver(const PlSlot& s) const {   // the bank-state version a slot's evaluation depends on (a lock-step slot: every chip's bank)
      if (!s.ls) return m_pl_bank_ver[s.bank];
      uint32_t v = 0;
      for (int c = 0; c < m_pimid_ls; c++) v += m_pl_bank_ver[pl_chip_bank(s, c)];
      return v;
    }
    void pl_index(PlBuf& P, int id) {   // file slot id under its bank(s)
      const PlSlot& s = P.S[id];
      if (s.bank < 0) return;
      if (!s.ls) { P.byBank[s.bank].push_back(id); return; }
      for (int c = 0; c < m_pimid_ls; c++) P.byBank[pl_chip_bank(s, c)].push_back(id);
    }
    uint32_t m_pl_ep = 1;
    int m_pl_mode = -1;   // -1 not set up, 0 = pimid_best (no pimid_ready_at or not bank-parallel), 1 = pl_best
    std::vector<FutureAction> m_pl_fa;   // the DRAM's future actions as seen last cycle
    /* PIMID (1.12.138): a count per 64-bit key in an open-addressing table (linear probing, deletion by backward shift):
     * no allocation per request, as an unordered_map node was */
    struct PlCount {
      std::vector<uint64_t> K; std::vector<int> V; size_t n = 0, mask = 0;
      static uint64_t h(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return k; }
      void grow() {
        std::vector<uint64_t> k0; std::vector<int> v0; k0.swap(K); v0.swap(V);
        const size_t cap = k0.empty() ? 64 : k0.size() * 2;
        K.assign(cap, 0); V.assign(cap, 0); mask = cap - 1; n = 0;
        for (size_t i = 0; i < k0.size(); i++) if (v0[i] > 0) { size_t j = h(k0[i]) & mask; while (V[j] > 0) j = (j + 1) & mask; K[j] = k0[i]; V[j] = v0[i]; n++; }
      }
      int get(uint64_t k) const {
        if (K.empty()) return 0;
        for (size_t j = h(k) & mask; V[j] > 0; j = (j + 1) & mask) if (K[j] == k) return V[j];
        return 0;
      }
      void inc(uint64_t k) {
        if ((n + 1) * 2 > K.size()) grow();
        size_t j = h(k) & mask;
        while (V[j] > 0) { if (K[j] == k) { V[j]++; return; } j = (j + 1) & mask; }
        K[j] = k; V[j] = 1; n++;
      }
      void dec(uint64_t k) {
        if (K.empty()) return;
        size_t j = h(k) & mask;
        while (V[j] > 0 && K[j] != k) j = (j + 1) & mask;
        if (V[j] <= 0) return;
        if (--V[j] > 0) return;
        n--;   // empty slot j: shift the following run back (keeps every key reachable from its home)
        size_t i = j;
        for (size_t x = (i + 1) & mask; V[x] > 0; x = (x + 1) & mask) {
          const size_t home = h(K[x]) & mask;
          if (((x - home) & mask) >= ((x - i) & mask)) { K[i] = K[x]; V[i] = V[x]; V[x] = 0; i = x; }
        }
      }
    };
    PlCount m_pl_rowcnt;   // queued requests per row (read + write + active queues)
    PlCount m_pl_wraddr;   // queued writes per address
    void pl_setup() {
      if (m_pl_mode >= 0) return;
      m_pl_row_lv = m_dram->m_levels.contains("row") ? m_dram->m_levels("row") : -1;
      m_pl_row_radix.clear();
      for (int l = 0; l <= m_pl_row_lv; l++) m_pl_row_radix.push_back(std::max(1, m_dram->m_organization.count[l]));
      m_pl_bank_radix.clear();
      size_t n = 1;
      for (int l = 0; l <= m_bank_addr_idx; l++) { m_pl_bank_radix.push_back(std::max(1, m_dram->m_organization.count[l])); n *= (size_t)m_pl_bank_radix.back(); }
      if (m_pimid_ls > 1) { m_pl_rank_stride = 1; for (int l = m_pimid_rank_lv + 1; l <= m_bank_addr_idx; l++) m_pl_rank_stride *= m_pl_bank_radix[l]; }
      m_pl_bank_ver.assign(n, 0);
      AddrVec_t probe(m_dram->m_levels.size(), 0);
      m_pl_mode = (m_pimid_bank_parallel && m_bank_addr_idx >= 0 && m_dram->m_commands.contains("ACT") &&
                   m_dram->pimid_ready_at(m_dram->m_commands("ACT"), probe) != -2) ? 1 : 0;
      if (m_rl_on && m_pl_mode == 0) throw std::runtime_error("pimid_rank_relay: the bank-parallel scheduler does not know this standard, and the plain one has no rule for the relays");
      for (int bi = 0; bi < 2; bi++) m_pb[bi].byBank.assign(m_pl_mode == 1 ? n : 0, {});
    }
    int pl_bank_flat(const AddrVec_t& a) const {
      int f = 0;
      for (int l = 0; l <= m_bank_addr_idx; l++) { if (a[l] < 0) return -1; f = f * m_pl_bank_radix[l] + a[l]; }
      return f;
    }
    bool pl_row_key(const AddrVec_t& a, uint64_t& k) const {
      if (m_pl_row_lv < 0) return false;
      k = 0;
      for (int l = 0; l <= m_pl_row_lv; l++) { if (a[l] < 0) return false; k = k * (uint64_t)m_pl_row_radix[l] + (uint64_t)a[l]; }
      return true;
    }
    int pl_row_count(const AddrVec_t& a) {   // queued requests on a's row; falls back to the scans if a has no row key
      uint64_t k;
      if (!pl_row_key(a, k)) {
        int n = 0;
        const int row_lv = m_dram->m_levels("row");
        for (ReqBuffer* b : {&m_read_buffer, &m_write_buffer, &m_active_buffer})
          for (auto it = b->begin(); it != b->end(); ++it) {
            bool same = true;
            for (int l = 0; l <= row_lv && same; l++) if (it->addr_vec[l] != a[l]) same = false;
            if (same) n++;
          }
        return n;
      }
      return m_pl_rowcnt.get(k);
    }
    bool pl_write_has(Addr_t a) const { return m_pl_wraddr.get((uint64_t)a) > 0; }
    /* the request just enqueued at the back of b */
    void pl_on_add(ReqBuffer* b) {
      pl_setup();
      const Request& r = b->buffer.back();
      hdb_count(b, r, 1);
      uint64_t k;
      if (pl_row_key(r.addr_vec, k)) m_pl_rowcnt.inc(k);
      if (b == &m_write_buffer) m_pl_wraddr.inc((uint64_t)r.addr);
      const int bi = (b == &m_read_buffer) ? 0 : (b == &m_write_buffer) ? 1 : -1;
      if (bi < 0 || m_pl_mode != 1) return;
      PlBuf& P = m_pb[bi];
      PlSlot s; s.it = std::prev(b->end()); s.seq = P.seq++; s.bank = pl_bank_flat(r.addr_vec); s.active = true; s.ls = pimid_ls(r);
      const int id = (int)P.S.size();
      P.S.push_back(s); P.act.push_back(id); P.live++;
      pl_index(P, id);
    }
    /* it is about to leave b */
    void pl_on_remove(ReqBuffer* b, ReqBuffer::iterator it) {
      hdb_count(b, *it, -1);
      uint64_t k;
      if (b == &m_read_buffer || b == &m_write_buffer || b == &m_active_buffer) {
        if (pl_row_key(it->addr_vec, k)) m_pl_rowcnt.dec(k);
      }
      if (b == &m_write_buffer) m_pl_wraddr.dec((uint64_t)it->addr);
      const int bi = (b == &m_read_buffer) ? 0 : (b == &m_write_buffer) ? 1 : -1;
      if (bi < 0 || m_pl_mode != 1) return;
      PlBuf& P = m_pb[bi];
      int id = (P.lastPick >= 0 && P.lastPick < (int)P.S.size() && !P.S[P.lastPick].dead && P.S[P.lastPick].it == it) ? P.lastPick : -1;
      if (id < 0) for (int i = 0; i < (int)P.S.size(); i++) if (!P.S[i].dead && P.S[i].it == it) { id = i; break; }
      if (id < 0) return;
      P.S[id].dead = true; P.live--; P.dead++;
    }
    void pl_activate(PlBuf& P, int id) { PlSlot& s = P.S[id]; if (!s.dead && !s.active) { s.active = true; P.act.push_back(id); } }
    void pl_bump_bank(int f) {
      m_pl_bank_ver[f]++;
      for (int bi = 0; bi < 2; bi++) for (int id : m_pb[bi].byBank[f]) pl_activate(m_pb[bi], id);
    }
    void pl_bump(const AddrVec_t& a) {   // a command is issued at a (or a refresh at a ends): every bank in its scope
      if (m_pl_mode != 1) return;
      const int f = pl_bank_flat(a);
      if (f >= 0 && (size_t)f < m_pl_bank_ver.size()) { pl_bump_bank(f); return; }
      if ((int)a.size() <= m_bank_addr_idx) { pl_bump_all(); return; }
      const int n = (int)m_pl_bank_ver.size();
      for (int g = 0; g < n; g++) {   // the banks whose address matches a at every level a names (-1: any)
        int r = g; bool in = true;
        for (int l = m_bank_addr_idx; l >= 0; l--) { const int v = r % m_pl_bank_radix[l]; r /= m_pl_bank_radix[l]; if (a[l] >= 0 && a[l] != v) { in = false; break; } }
        if (in) pl_bump_bank(g);
      }
    }
    void pl_bump_all() {
      m_pl_ep++;
      for (int bi = 0; bi < 2; bi++) for (int id = 0; id < (int)m_pb[bi].S.size(); id++) pl_activate(m_pb[bi], id);
    }
    void pl_compact(PlBuf& P) {
      std::vector<PlSlot> S2; S2.reserve(P.live);
      for (auto& s : P.S) if (!s.dead) S2.push_back(s);
      P.S.swap(S2);
      P.act.clear();
      for (auto& v : P.byBank) v.clear();
      for (auto& b : P.wheel) b.clear();
      P.waiting = 0;
      decltype(P.far) w; P.far.swap(w);
      for (int id = 0; id < (int)P.S.size(); id++) {
        PlSlot& s = P.S[id];
        pl_index(P, id);
        if (s.active) { s.inHeap = -1; P.act.push_back(id); } else { s.inHeap = s.nb; pl_wait(P, s.nb, id); }
      }
      P.dead = 0; P.lastPick = -1;
    }
    /* once per cycle, before the picks */
    void pl_cycle() {
      pl_setup();
      if (m_pl_mode != 1) return;
      /* a refresh that ended changes the states in its scope: the DRAM removes a future action when it runs and
       * appends new ones, so last cycle's list, walked in order against this cycle's, names the ones that ran */
      const auto& F = m_dram->m_future_actions;
      if (!m_pl_fa.empty() || !F.empty()) {
        size_t i = 0;
        bool ran = false;
        for (const auto& old : m_pl_fa) {
          if (i < F.size() && F[i].clk == old.clk && F[i].cmd == old.cmd && F[i].addr_vec == old.addr_vec) { i++; continue; }
          pl_bump(old.addr_vec);   // it ran
          ran = true;
        }
        if (ran || i != F.size()) m_pl_fa.assign(F.begin(), F.end());   // copied only when the list changed
      }
      for (int bi = 0; bi < 2; bi++) {
        PlBuf& P = m_pb[bi];
        if (P.dead > 256 && P.dead > P.live) pl_compact(P);
        if (P.waiting > 0) {   // this clock's bucket (the tick runs every clock, so each bucket comes due in turn)
          std::vector<int>& B = P.wheel[(size_t)(m_clk & (kPlWheel - 1))];
          if (!B.empty()) {
            P.waiting -= B.size();
            for (size_t j = 0; j < B.size(); j++) pl_due(P, m_clk, B[j]);
            B.clear();
          }
        }
        while (!P.far.empty() && P.far.top().first <= m_clk) {
          const int id = P.far.top().second; const Clk_t t = P.far.top().first; P.far.pop();
          pl_due(P, t, id);
        }
      }
    }
    /* pimid_best over the read (bi 0) or write (bi 1) queue */
    bool pl_best(int bi, ReqBuffer& buf, const PlKeys& used, ReqBuffer::iterator& out) {
      if (m_pl_mode != 1) return pimid_best(buf, used, out);
      if (m_pb[bi].act.empty()) return false;   // nothing that can be ready (as pimid_best over it: no pick, no counter)
      PlBuf& P = m_pb[bi];
      int cand = -1;
      bool cand_hit = false;
      size_t k = 0;
      for (size_t i = 0; i < P.act.size(); i++) {
        const int id = P.act[i];
        PlSlot& s = P.S[id];
        if (s.dead) { s.active = false; continue; }
        const bool known = s.cached && s.ep == m_pl_ep && s.bank >= 0 && s.ver == pl_ver(s);
        if (known && m_clk < s.nb) { s.active = false; if (s.inHeap != s.nb) { s.inHeap = s.nb; pl_wait(P, s.nb, id); } continue; }   // dormant (see above)
        P.act[k++] = id;
        auto it = s.it;
        if (s.ls) {   /* PIMID (1.12.151): a lock-step host request -- its rank-wide command, ready when every chip taking it is
                       * (the latest of their ready clocks; dormant until then unless a bank of one of its chips changes) */
          it->command = ls_group_cmd(*it);
          if (ls_taken(used)) continue;
          if (!known) { s.cmd = it->command; s.cached = s.bank >= 0; s.ep = m_pl_ep; s.ver = s.bank >= 0 ? pl_ver(s) : 0; }
          Clk_t ra = -1;
          for (int c = 0; c < m_pimid_ls; c++) if (m_ls_sel[c]) { const Clk_t r = m_dram->pimid_ready_at(it->command, m_ls_a[c]); if (r > ra) ra = r; }
          if (m_dram->m_command_meta(it->command).is_opening) {
            for (int c = 0; c < m_pimid_ls; c++) if (m_ls_sel[c]) ra = std::max(ra, pum_gate_act(m_ls_a[c]));
          }
          { const Clk_t h = hdb_ready_at(*it, it->command); if (h > ra) ra = h; }   // PIMID (1.12.169): the host data bus
          if (ra >= 0 && m_clk < ra) {
            s.nb = ra;
            if (s.cached) { s.active = false; if (s.inHeap != s.nb) { s.inHeap = s.nb; pl_wait(P, s.nb, id); } k--; }
            continue;
          }
          s.nb = 0;
          if (m_pum_parallel) {   // (1.14.19) no ordinary command reaches a held subarray
            bool held = false;
            for (int c = 0; c < m_pimid_ls; c++) if (m_ls_sel[c] && pum_sub_held(m_ls_a[c])) { held = true; break; }
            if (held) continue;
          }
          if (!ls_pd_ok()) continue;
          if (hdb_dir_blocked(*it, false)) continue;   // PIMID (1.12.173): the host write drain
          if (m_rl_on && rl_blocked(*it)) continue;    // (1.14.27): the host goes first on the rank's wires
          if (pimid_ca_host(*it) && m_clk < m_pimid_ca_free) { s_pimid_ca_waits++; continue; }
          if (m_dram->m_command_meta(it->command).is_closing && ls_close_blocked(&(*it))) continue;
        } else {
        bool taken = false;
        for (const auto& u : used) if (pimid_same_bank(u, it->addr_vec)) { taken = true; break; }
        if (taken) continue;
        if (hdb_bp_blocks(*it)) { s_pimid_bp_holds++; continue; }   // (1.14.26): bypass limit
        if (!known) {
          s.cmd = m_dram->get_preq_command(it->final_command, it->addr_vec);
          s.cached = s.bank >= 0; s.ep = m_pl_ep; s.ver = s.bank >= 0 ? m_pl_bank_ver[s.bank] : 0;
        }
        it->command = s.cmd;
        Clk_t ra = m_dram->pimid_ready_at(it->command, it->addr_vec);
        if (m_dram->m_command_meta(it->command).is_opening) ra = std::max(ra, pum_gate_act(it->addr_vec));
        { const Clk_t h = hdb_ready_at(*it, it->command); if (h > ra) ra = h; }   // PIMID (1.12.169): the host data bus
        if (ra >= 0 && m_clk < ra) {   // not ready (= !check_ready, or the host data bus is busy): dormant until ra
          s.nb = ra;
          if (s.cached) { s.active = false; if (s.inHeap != s.nb) { s.inHeap = s.nb; pl_wait(P, s.nb, id); } k--; }
          continue;
        }
        s.nb = 0;
        if (m_pum_parallel && pum_sub_held(it->addr_vec)) continue;   // (1.14.19) no ordinary command reaches a held subarray
        if (!pd_ok(it->addr_vec)) continue;   // = !pimid_ready
        if (hdb_dir_blocked(*it, false)) continue;   // PIMID (1.12.173): the host write drain
        if (pimid_ca_host(*it) && m_clk < m_pimid_ca_free) { s_pimid_ca_waits++; continue; }   // PIMID 1.12.18: the DIMM CA bus is busy
        if (m_dram->m_command_meta(it->command).is_closing && pimid_close_blocked(it->addr_vec)) continue;   // (1.12.151): a lock-step entry holds its bank on every chip
        }
        const bool hit = (it->command == it->final_command);
        if (cand < 0) { cand = id; cand_hit = hit; continue; }
        const PlSlot& c = P.S[cand];
        if ((hit && !cand_hit) ||
            (hit == cand_hit && (it->arrive < c.it->arrive || (it->arrive == c.it->arrive && s.seq < c.seq)))) {
          cand = id;
          cand_hit = hit;
        }
      }
      P.act.resize(k);
      if (cand < 0) return false;
      P.lastPick = cand;
      out = P.S[cand].it;
      return true;
    }

    /* PIMID 1.12.18 (host closed page): the auto-precharge is chosen AT ISSUE.
     * A host (source 1/3, lock-step shadows 4/6) column command becomes RDA/WRA only when no other queued request
     * hits the same row of the same bank -- the close-when-no-pending-hit behaviour of a closed-page controller
     * (Synopsys uMCTL2 SCHED.PAGECLOSE, reset 1: "bank is kept open only while there are page hit transactions
     * available in the CAM to that bank"). An earlier version translated every host RD/WR to
     * RDA/WRA at send, which re-opened the row for each of a sequential stream's queued hits. */
    bool pimid_pending_hit(ReqBuffer& buf, const ReqBuffer::iterator& self) {
      const int row_lv = m_dram->m_levels("row");
      for (auto it = buf.begin(); it != buf.end(); ++it) {
        if (&(*it) == &(*self)) continue;
        bool same = true;
        for (int l = 0; l <= row_lv && same; l++) if (it->addr_vec[l] != self->addr_vec[l]) same = false;
        if (same) return true;
      }
      return false;
    }
    void pimid_choose_autoprecharge(ReqBuffer::iterator& req_it) {
      const int s = req_it->source_id;
      const bool relay = m_rl_on && s == 8;   // (1.14.27): a relay's transfer closes its row behind it, whatever the host's row policy
      if (!m_pimid_host_autoprecharge && !relay) return;
      if (!(s == 1 || s == 3 || s == 4 || s == 6 || relay)) return;
      if (req_it->command != req_it->final_command) return;   // not the column command yet
      if (!(m_dram->m_commands.contains("RD") && m_dram->m_commands.contains("WR") && m_dram->m_commands.contains("RDA") &&
            m_dram->m_commands.contains("WRA"))) return;   // 1.12.18: the plugin never sets the flag then; belt and braces
      const int rd = m_dram->m_commands("RD"), wr = m_dram->m_commands("WR");
      if (req_it->command != rd && req_it->command != wr) return;
      if (pl_row_count(req_it->addr_vec) > 1) return;   // a queued hit keeps the row open (PIMID (1.12.127): = pimid_pending_hit
                                                        // over the read, write and active queues, by index; the request itself is one of the count)
      const int ap = m_dram->m_commands(req_it->command == rd ? "RDA" : "WRA");
      if (pimid_ls(*req_it) ? !ls_ready(ap) : !pimid_ready(ap, req_it->addr_vec)) return;   // not ready as RDA/WRA this cycle: plain RD/WR (the row stays open)
                                                                                              // (1.12.151): a lock-step request on every chip (ls_group_cmd set by the caller)
      if (hdb_host(*req_it, ap) && m_clk < hdb_ready_at(*req_it, ap)) return;   // PIMID (1.12.173): the host column spacing
      req_it->command = ap;
      req_it->final_command = ap;
    }
    /* issue req_it from buffer: the same steps as tick() step 4 */
    void pimid_issue(ReqBuffer::iterator req_it, ReqBuffer* buffer) {
      if (req_it->is_stat_updated == false) {
        if (buffer != &m_priority_buffer) tt_first(*req_it);   // (1.14.27)
        update_request_stats(req_it);
      }
      const bool ls = pimid_ls(*req_it);
      if (ls) req_it->command = ls_group_cmd(*req_it);   // PIMID (1.12.151): the rank-wide command and the chips that take it
      rf_before_issue(*req_it, buffer == &m_priority_buffer);   // (1.14.27)
      pimid_choose_autoprecharge(req_it);   // PIMID 1.12.18
      if (m_rl_dbg && (pimid_is_relay(*req_it) || buffer == &m_priority_buffer || req_it->source_id == 0)) {   // PIMID_RELAY_DEBUG=lo:hi
        static long lo = -1, hi = -1;
        if (lo < 0) sscanf(m_rl_dbg, "%ld:%ld", &lo, &hi);
        if ((long)m_clk >= lo && (long)m_clk < hi) {
          std::string v; for (int x : req_it->addr_vec) v += std::to_string(x) + " ";
          fprintf(stderr, "RLCMD %ld src %d cmd %s at %s arrive %ld\n", (long)m_clk, req_it->source_id, std::string(m_dram->m_commands(req_it->command)).c_str(), v.c_str(), (long)req_it->arrive);
        }
      }
      if (m_dram->m_command_meta(req_it->command).is_refreshing) {   // (1.14.19) the refresh bookkeeping
        s_pum_ref_cmds++;
        if (pum_any_held(req_it->addr_vec)) s_pum_ref_overlap++;
        pum_ref_note(req_it->command, req_it->addr_vec);
      }
      /* (1.14.19) parallel: the bank's last ordinary ACT or PRE (and its
       * subarray), and the debug check that no ordinary command reaches a
       * subarray a primitive holds. */
      if (m_pum_parallel && !m_dram->m_command_meta(req_it->command).is_refreshing) {
        auto note = [&](const AddrVec_t& av) {
          if (pum_sub_held(av)) s_pum_ord_overlap++;
        };
        if (ls) { for (int c = 0; c < m_pimid_ls; c++) if (m_ls_sel[c]) note(m_ls_a[c]); }
        else note(req_it->addr_vec);
      }
      if (ls) {   /* PIMID (1.12.151): one rank-wide command, issued in this cycle to every chip that needs it */
        const bool opening = m_dram->m_command_meta(req_it->command).is_opening;
        const int c0 = req_it->addr_vec[m_pimid_rank_lv] % m_pimid_ls;
        for (int c = 0; c < m_pimid_ls; c++) {
          if (!m_ls_sel[c]) continue;
          pd_issued(m_ls_a[c]);
          pl_bump(m_ls_a[c]);
          if (opening) pimid_win_count(req_it->command, m_ls_a[c], req_it->arrive);   // PIMID (1.12.273)
          pum_issue_dram(req_it->command, m_ls_a[c], true);
          if (opening) pimid_count_act(req_it->source_id, c != c0);   // every chip's ACT (energy); chips past chip 0 also as shadow ACTs
        }
      } else {
      pd_issued(req_it->addr_vec);   // PIMID 1.12.19
      pl_bump(req_it->addr_vec);   // PIMID (1.12.127): its bank's state may change
      if (m_dram->m_command_meta(req_it->command).is_opening) pimid_win_count(req_it->command, req_it->addr_vec, req_it->arrive);   // PIMID (1.12.273)
      pum_issue_dram(req_it->command, req_it->addr_vec, true);
      if (m_dram->m_command_meta(req_it->command).is_opening) pimid_count_act(req_it->source_id, false);   // PIMID 1.12.18; 1.12.18: the host's share
      }
      if (pimid_ca_host(*req_it) && req_it->command >= 0 && req_it->command < (int)m_pimid_ca_occ.size()) {   // PIMID 1.12.18
        m_pimid_ca_free = m_clk + m_pimid_ca_occ[req_it->command];
        s_pimid_ca_cmds++; if (m_dram->m_command_meta(req_it->command).is_opening) s_pimid_ca_acts++;   // (1.12.151): one CA slot per rank-wide command
      }
      cp_note(*req_it, req_it->command);   // (1.14.22): the bound probe
      if (m_rl_on && pimid_is_relay(*req_it)) {   // (1.14.27): its burst takes the rank's wires
        if (req_it->command >= 0 && req_it->command < (int)m_hdb_col.size() && m_hdb_col[req_it->command]) {
          rl_note(req_it->addr_vec, req_it->command);
          if (req_it->type_id == Request::Type::Write) s_rl_wr++; else s_rl_rd++;
          if (m_hdb_bp_on) hdb_bp_reset_group(hdb_node(m_bank_addr_idx, req_it->addr_vec));
        }
      } else if (hdb_host(*req_it, req_it->command)) {
        { const int bn = hdb_node(m_hdb_buslv, req_it->addr_vec); if (bn >= 0 && bn < (int)m_hdb_freeu.size()) m_hdb_freeu[bn] = m_clk + m_hdb_burst; }   // (1.14.22): the request's own bus
        s_hdb_cmds++;
        if (req_it->type_id == Request::Type::Write) m_hdb_turn_wr++; else m_hdb_turn_rd++;   // (1.14.26)
        if (req_it->arrive >= 0 && m_clk >= req_it->arrive) {
          const uint64_t w = (uint64_t)(m_clk - req_it->arrive);
          if (req_it->type_id == Request::Type::Write) { if (w > s_pimid_host_wr_max_wait) s_pimid_host_wr_max_wait = w; }
          else { if (w > s_pimid_host_rd_max_wait) { s_pimid_host_rd_max_wait = w; s_pimid_host_rd_max_at = (uint64_t)m_clk; } }
        }
        if (m_hdb_bp_on) hdb_bp_reset_group(hdb_node(m_bank_addr_idx, req_it->addr_vec));
        for (int l = 0; l <= m_hdb_top; l++) {
          auto& v = m_hdb_last[l][req_it->command];
          if (v.empty()) continue;
          const int n = hdb_node(l, req_it->addr_vec);
          if (n >= 0) v[n] = m_clk;
        }
      } else if (m_hdb_bp_on && !pimid_is_host(*req_it) && req_it->command >= 0 &&
                 req_it->command < (int)m_hdb_col.size() && m_hdb_col[req_it->command]) {   // (1.14.26): PE column cmd in group
        const int g = hdb_node(m_bank_addr_idx, req_it->addr_vec);
        const int c = (m_pimid_rank_lv >= 0 && m_pimid_rank_lv < (int)req_it->addr_vec.size())
                          ? (req_it->addr_vec[m_pimid_rank_lv] % m_pimid_ls) : -1;
        if (g >= 0 && g < m_bp_groups && c >= 0 && c < m_pimid_ls && hdb_bp_waiting(g)) {
          int& cnt = m_bp_counts[g * m_pimid_ls + c];
          cnt++;
          if (cnt > m_bp_max[g]) m_bp_max[g] = cnt;
        }
      }   // PIMID (1.12.169): the burst takes the host data bus
      if (req_it->command == req_it->final_command) {
        if (buffer != &m_priority_buffer) tt_last(*req_it);   // (1.14.27)
        if (req_it->type_id == Request::Type::Read) {
          req_it->depart = m_clk + m_dram->m_read_latency;
          pending.push_back(*req_it);
        } else if (req_it->type_id == Request::Type::Write) {
          req_it->depart = m_clk + m_dram->m_read_latency;   /* as tick(): 1.11.96 */
          if (req_it->callback) {
            req_it->callback(*req_it);
          }
        }
        pl_on_remove(buffer, req_it);   // PIMID (1.12.127)
        buffer->remove(req_it);
      } else {
        if (m_dram->m_command_meta(req_it->command).is_opening) {
          if (m_active_buffer.enqueue(*req_it)) {
            pl_on_add(&m_active_buffer);   // PIMID (1.12.127)
            pl_on_remove(buffer, req_it);
            buffer->remove(req_it);
          }
        }
      }
    }

    void pimid_tick_bank_parallel() {
      tt_tick();   // PIMID (1.14.27): the timetable's clock, before this clock's commands
      /* PIMID 1.12.18 (write drain): the standard
       * watermark write-drain mode, Ramulator's own set_write_mode: write mode
       * is entered when the write queue holds more than wr_high_watermark x
       * its size or no read is pending, and left when it holds less than
       * wr_low_watermark x its size while a read is pending. PIMID emits the
       * published ratio, a high/low water mark of 32/16 on a 48-entry write
       * queue per channel (Chatterjee et al., "Staged Reads", HPCA 2012,
       * Table 1 p.2 and p.6): 2/3 and 1/3 of the queue in use. In
       * bank-parallel mode the queue in use is the per-bank-scaled buffer
       * (32 x banks per channel, setup()), so the marks are fractions of that.
       * Every source counts (device, host, lock-step shadows 4/6; outside-ROI
       * 2/3): they all occupy the queue. Bank-parallel mode bypassed this. */
      set_write_mode();
      hdb_set_mode();   // PIMID (1.12.173): the host write drain
      if (m_rl_stn) rl_tick();   // (1.14.27)
      hdb_bp_tick();    // PIMID (1.14.26): bypass-limit hold safety timer
      if (m_read_buffer.size() == 0 && m_write_buffer.size() == 0 && m_active_buffer.size() == 0 && m_priority_buffer.size() == 0) {
        /* PIMID (1.12.138): every queue is empty. The loop below would find nothing at its first pick and only tell the row
         * policy and the plugins so (no request exists for the scheduler's indexes to track: pl_cycle catches up, from
         * the DRAM's future-action list, at the next cycle with a request). */
        ReqBuffer::iterator none;
        m_rowpolicy->update(false, none);
        for (auto plugin : m_plugins) plugin->update(false, none);
        return;
      }
      pl_cycle();   // PIMID (1.12.127)
      PlKeys& used = m_pl_used;   // PIMID (1.12.140): storage kept between cycles
      used.clear();
      int issued = 0;
      /* PIMID 1.12.18: a BANK-scoped priority request -- the row
       * policy's close-row PRE (ClosedRowPolicy, cap 4, on DDR4/DDR5) -- is
       * that bank's own command. The 1.12.17 port applied the single-requester
       * rule to every priority request (a head that is not ready stops the
       * whole channel; it issues only as the cycle's first command), which is
       * right for rank/channel maintenance (REFab, PREA) but made each per-bank
       * PRE -- not ready until tWR after the bank's last write -- stall every
       * other bank: the co-sim DDR5 MPI flush (61k writes over ~16 banks)
       * drained at ~50 DRAM cycles per write, one bank at a time. Now a pending
       * bank-scoped PRE blocks only its own bank until it issues; a
       * rank/channel-scoped head keeps the old rule. */
      const bool bankScopedHead = m_priority_buffer.size() != 0 &&
                                  m_priority_buffer.begin()->addr_vec[m_bank_addr_idx] != -1;
      /* PIMID (1.14.26): maintenance addressed to one rank (the refresh of DDR3/4/5 and LPDDR5 and the precharge-all before
       * it) is that rank's own, as a bank's PRE is the bank's. In a chip split every chip is a rank of this DRAM, and
       * under the old rule each chip's refresh stopped the channel until the one before it was out: 64 chips stood
       * still for 0.9 us at every tREFI. Now a waiting refresh holds back new requests to its own rank only. In one
       * clock the chips of one real rank may take theirs together (one command on the rank's CA bus). Maintenance
       * addressed to the channel (HBM, GDDR6) keeps the old rule. */
      auto rankScoped = [&](const AddrVec_t& a) { return m_bank_addr_idx > 1 && a[m_bank_addr_idx] == -1 && a[1] != -1; };
      const bool chanScopedHead = m_priority_buffer.size() != 0 && !bankScopedHead && !rankScoped(m_priority_buffer.begin()->addr_vec);
      int maintGroup = -1;   // the real rank that took a maintenance command in this clock
      for (int n = 0; n < m_pimid_banks_per_channel; n++) {
        ReqBuffer::iterator req_it;
        ReqBuffer* buffer = nullptr;
        bool found = false;
        PlKeys& blocked = m_pl_blocked;   // used banks + banks with a pending, not-ready PRE (PIMID (1.12.140): storage kept)
        blocked.clear();
        for (const auto& k : used) blocked.push(k);
        PlKeys& rankWait = m_pl_rankwait;   // ranks whose refresh waits (it holds back new requests, not rows being opened)
        rankWait.clear();
        ReqBuffer::iterator rankIt;
        bool rankReady = false;
        if (m_priority_buffer.size() != 0 && !chanScopedHead) {
          // 0. bank- and rank-scoped priority requests, in order, up to the first channel-scoped one
          for (auto it = m_priority_buffer.begin(); it != m_priority_buffer.end(); ++it) {
            if (it->addr_vec[m_bank_addr_idx] == -1) {
              if (!rankScoped(it->addr_vec)) break;
              if (it->final_command == m_pum_ref_cmd && pum_any_held(it->addr_vec)) continue;   // held by a primitive: it waits, its rank does not
              if (!rankReady) {
                bool busy = maintGroup >= 0 && it->addr_vec[1] / m_pimid_ls != maintGroup;
                for (const auto& k : blocked) if (busy || pimid_same_bank(k, it->addr_vec)) { busy = true; break; }
                if (!busy) {
                  it->command = m_dram->get_preq_command(it->final_command, it->addr_vec);
                  if (pimid_ready(it->command, it->addr_vec)) {
                    const bool held = m_dram->m_command_meta(it->command).is_closing && ls_active_holds(it->addr_vec);   // (1.14.27)
                    if (held) s_rf[3]++;
                    if (!held) { rankIt = it; rankReady = true; }
                  }
                }
              }
              rankWait.push(it->addr_vec);
              continue;
            }
            bool taken = false;
            for (const auto& k : blocked) if (pimid_same_bank(k, it->addr_vec)) { taken = true; break; }
            if (taken) continue;
            it->command = m_dram->get_preq_command(it->final_command, it->addr_vec);
            if (pimid_ready(it->command, it->addr_vec)) { req_it = it; buffer = &m_priority_buffer; found = true; break; }
            blocked.push(it->addr_vec);   // its bank waits for it
          }
        }
        /* (1.14.19) in a PuM cell a ready maintenance refresh goes before the
         * active buffer: a primitive waits for it, and an active stream could
         * otherwise keep the priority head from ever being the first command
         * (a refresh starvation the primitive must not turn into a deadlock). */
        if (!found && m_pimid_pum_cell && rankReady) { req_it = rankIt; buffer = &m_priority_buffer; found = true; }
        if (!found && m_pimid_pum_cell && issued == 0 && chanScopedHead) {
          req_it = m_priority_buffer.begin();
          req_it->command = m_dram->get_preq_command(req_it->final_command, req_it->addr_vec);
          if (req_it->final_command == m_pum_ref_cmd && pum_any_held(req_it->addr_vec)) {
            /* held by a primitive: leave it */
          } else if (pimid_ready(req_it->command, req_it->addr_vec)) {
            buffer = &m_priority_buffer;
            found = true;
          }
        }
        // 1. requests already activating
        if (!found && pimid_best(m_active_buffer, blocked, req_it)) { buffer = &m_active_buffer; found = true; }
        // 2. maintenance (refresh) keeps schedule_request's rule: when its head is
        //    not ready nothing else issues; it is served only as the cycle's first command
        if (!found && rankReady) { req_it = rankIt; buffer = &m_priority_buffer; found = true; }
        if (!found) for (const auto& k : rankWait) blocked.push(k);   // a waiting refresh: no new request to its rank
        if (!found && chanScopedHead) {
          if (issued > 0) break;
          req_it = m_priority_buffer.begin();
          req_it->command = m_dram->get_preq_command(req_it->final_command, req_it->addr_vec);
          /* (1.14.19) a refresh held off by a PuM primitive's bank (its
           * REFab or a prerequisite close) stays queued without stopping the
           * channel's other banks */
          if (req_it->final_command == m_pum_ref_cmd && pum_any_held(req_it->addr_vec)) {
            /* leave it queued */
          } else if (!pimid_ready(req_it->command, req_it->addr_vec)) {
            break;
          } else {
            buffer = &m_priority_buffer;
            found = true;
          }
        }
        // 3. reads and writes: no shared data bus, so both are candidates
        if (!found) {
          ReqBuffer::iterator r, w;
          /* PIMID (1.12.127): = pimid_best over both queues (see pl_best). The queue that cannot win is not evaluated:
           * outside write mode a read candidate wins over any write, inside it a write wins over any read, and with
           * the CA bus free an evaluation that does not pick has no other effect (the CA-bus wait counter counts
           * only while the bus is busy, and then both queues are evaluated as before). */
          const bool ca_busy = m_pimid_host_ca && m_clk < m_pimid_ca_free;
          bool fr = false, fw = false;
          if (!m_is_write_mode) {
            fr = pl_best(0, m_read_buffer, blocked, r);
            if (!fr || ca_busy) fw = pl_best(1, m_write_buffer, blocked, w);
          } else {
            fw = pl_best(1, m_write_buffer, blocked, w);
            if (!fw || ca_busy) fr = pl_best(0, m_read_buffer, blocked, r);
          }
          if (fr && fw) {
            /* PIMID 1.12.18 (write drain): reads beat writes outside write
             * mode, writes win inside it; each is row-hit first, then oldest
             * (pimid_best). A lone candidate always issues (below). */
            if (!m_is_write_mode) { req_it = r; buffer = &m_read_buffer; }
            else { req_it = w; buffer = &m_write_buffer; }
            found = true;
          } else if (fr) { req_it = r; buffer = &m_read_buffer; found = true; }
          else if (fw) { req_it = w; buffer = &m_write_buffer; found = true; }
        }
        m_rowpolicy->update(found, req_it);
        for (auto plugin : m_plugins) plugin->update(found, req_it);
        if (!found) break;
        const bool maintenance = (buffer == &m_priority_buffer) && chanScopedHead;
        if (buffer == &m_priority_buffer && rankScoped(req_it->addr_vec)) maintGroup = req_it->addr_vec[1] / m_pimid_ls;
        m_pl_key = req_it->addr_vec;   // PIMID (1.12.140): storage kept (req_it may leave its queue at the issue)
        pimid_issue(req_it, buffer);
        used.push(m_pl_key);
        issued++;
        if (maintenance) break;   // a maintenance command may span every bank of its scope
      }
    }

    void pimid_maintenance_state(std::ostream& o) override {   // PIMID (1.14.27)
      auto one = [&](const char* q, Request& q0) {
        const int pre = m_dram->get_preq_command(q0.final_command, q0.addr_vec);
        o << "[ramulator]   " << q << ": final " << m_dram->m_commands(q0.final_command) << ", next " << m_dram->m_commands(pre) << ", source " << q0.source_id << ", arrived " << q0.arrive << ", node";
        for (size_t l = 0; l < q0.addr_vec.size(); l++) o << " " << q0.addr_vec[l];
        o << ", ready " << (pimid_ready(pre, q0.addr_vec) ? 1 : 0) << (pimid_ls(q0) ? ", lock step" : "") << std::endl; };
      o << "[ramulator]   clock " << m_clk << "; queues: maintenance " << m_priority_buffer.size() << ", active " << m_active_buffer.size() << ", read " << m_read_buffer.size() << ", write " << m_write_buffer.size()
        << "; write mode " << m_is_write_mode << std::endl;
      std::map<std::string, int> kinds; int n = 0;
      for (auto& q0 : m_priority_buffer) { std::string k(m_dram->m_commands(q0.final_command)); for (size_t l = 0; l < q0.addr_vec.size() && l < 2; l++) k += " " + std::to_string(q0.addr_vec[l]); if (q0.addr_vec[m_bank_addr_idx] != -1) k += " one bank"; kinds[k]++; }
      for (const auto& k : kinds) o << "[ramulator]   waiting: " << k.first << ": " << k.second << std::endl;
      for (auto& q0 : m_priority_buffer) { if (n++ >= 24) break; one("maintenance", q0); }
      n = 0; for (auto& q0 : m_active_buffer) { if (n++ >= 24) break; one("active", q0); }
      n = 0; for (auto& q0 : m_read_buffer) { if (n++ >= 8) break; one("read", q0); }
      n = 0; for (auto& q0 : m_write_buffer) { if (n++ >= 8) break; one("write", q0); }
    }
    /**
     * @brief    Helper function to check if a request is hitting an open row
     * @details
     * 
     */
    bool is_row_hit(ReqBuffer::iterator& req)
    {
        return m_dram->check_rowbuffer_hit(req->final_command, req->addr_vec);
    }
    /**
     * @brief    Helper function to check if a request is opening a row
     * @details
     * 
    */
    bool is_row_open(ReqBuffer::iterator& req)
    {
        return m_dram->check_node_open(req->final_command, req->addr_vec);
    }

    /**
     * @brief    
     * @details
     * 
     */
    void pimid_ctrl_totals(uint64_t& hits, uint64_t& misses, uint64_t& conflicts, uint64_t& refreshes) const override {   // PIMID 1.11.98
      hits += s_row_hits; misses += s_row_misses; conflicts += s_row_conflicts;
      if (m_refresh) refreshes += m_refresh->pimid_num_refresh();
    }
    /* PIMID (1.14.21): the live values, for the DRAM trace header. The write buffer's thresholds are fractions of its size:
     * write mode starts above high x size (or when no read waits) and ends below low x size (while a read waits). */
    std::string pimid_describe() const override {
      char b[640];
      const int cap = m_scheduler ? m_scheduler->pimid_row_hit_cap() : -1;
      snprintf(b, sizeof(b),
               "read buffer %zu, write buffer %zu, active buffer %zu, priority buffer %zu requests per channel (%s); "
               "write-drain high watermark %.2f, low watermark %.2f of the write buffer (%s); consecutive row-hit cap %s",
               m_read_buffer.max_size, m_write_buffer.max_size, m_active_buffer.max_size, m_priority_buffer.max_size,
               m_pimid_bank_parallel ? "bank-parallel controller: every bank has its own requester, so the read, write and active buffers are the default size times the banks of the channel" : "default sizes",
               (double)m_wr_high_watermark, (double)m_wr_low_watermark,
               (m_config["wr_high_watermark"] || m_config["wr_low_watermark"]) ? "set by the run's controller config" : "the controller's compiled defaults",
               cap < 0 ? "none" : std::to_string(cap).c_str());
      return std::string(b);
    }
    uint64_t s_pimid_activates = 0;   // PIMID 1.12.18
    void pimid_cmd_totals(uint64_t& activates) const override { activates += s_pimid_activates; }
    /* PIMID (1.12.273): the activation window (tFAW) at each ACT this controller issues, probed just before it issues: an ACT
     * under a kept window waited for it when the window's bound was later than every other constraint's bound and than
     * the request's arrival -- the DRAM cycles between are the window's share of its wait. A breach (issued inside a
     * full window) cannot happen: check_ready holds the window; it is counted to show it. Counting only. */
    uint64_t s_win_probed = 0, s_win_kept = 0, s_win_acts = 0, s_win_cycles = 0, s_win_max = 0, s_win_brk = 0;
    /* PIMID (1.12.286): the same counts by window unit: the address prefix down to the level the window sits at */
    struct PimidWinUnit { std::vector<int> path; uint64_t acts = 0, waited = 0, cycles = 0, maxd = 0, brk = 0; };
    std::unordered_map<uint64_t, PimidWinUnit> m_win_units;
    void pimid_win_count(int command, const AddrVec_t& a, Clk_t arrive) {
      /* (1.14.19) the shared PuM activation ledger sees this ACT at the clock it
       * is issued, whether or not the standard keeps an activation window. */
      if (m_dram->m_command_meta(command).is_opening) pum_note_act(a);
      Clk_t w = -1, o = -1; bool has = false, brk = false; int wlv = -1;
      if (!m_dram->pimid_window_probe(command, a, w, o, has, brk, wlv)) return;
      s_win_probed++;
      if (has) s_win_kept++;
      if (brk) s_win_brk++;
      PimidWinUnit* u = nullptr;
      if (has && wlv >= 0) {
        uint64_t key = (uint64_t)wlv;
        for (int l = 0; l <= wlv; l++) key = (key << 12) | (uint64_t)((a[l] + 1) & 0xfff);
        u = &m_win_units[key];
        if (u->path.empty()) u->path.assign(a.begin(), a.begin() + wlv + 1);
        u->acts++;
        if (brk) u->brk++;
      }
      const Clk_t b = std::max(o, arrive);
      if (w > b) {
        const uint64_t d = (uint64_t)(w - b);
        s_win_acts++; s_win_cycles += d; if (d > s_win_max) s_win_max = d;
        if (u) { u->waited++; u->cycles += d; if (d > u->maxd) u->maxd = d; }
      }
    }
    void pimid_win_units(std::map<std::string, std::array<uint64_t, 5>>& units) const override {
      for (const auto& kv : m_win_units) {
        const PimidWinUnit& u = kv.second;
        std::string n;
        for (size_t l = 0; l < u.path.size(); l++) {
          if (l) n += ".";
          n += std::string(m_dram->m_levels((int)l));
          n += std::to_string(u.path[l]);
        }
        auto& e = units[n];
        e[0] += u.acts; e[1] += u.waited; e[2] += u.cycles; if (u.maxd > e[3]) e[3] = u.maxd; e[4] += u.brk;
      }
    }
    void pimid_win_totals(uint64_t& probed, uint64_t& kept, uint64_t& acts, uint64_t& cycles, uint64_t& maxd, uint64_t& brk) const override {
      probed += s_win_probed; kept += s_win_kept; acts += s_win_acts; cycles += s_win_cycles; brk += s_win_brk;
      if (s_win_max > maxd) maxd = s_win_max;
    }
    void pimid_pd_totals(uint64_t& pdUnitCycles, uint64_t& units, uint64_t& exits) const override {   // PIMID 1.12.19
      if (!m_pimid_pd) return;
      uint64_t c = s_pimid_pd_cycles;
      for (size_t u = 0; u < m_pd_in.size(); u++) if (m_pd_in[u]) c += (uint64_t)(m_clk - m_pd_since[u]);
      pdUnitCycles += c; units += m_pd_in.size(); exits += s_pimid_pd_exits;
    }
    bool pimid_relay_state(const AddrVec_t& a, int bursts, std::function<void()> cb) override {   // PIMID (1.14.27)
      const int k = m_rl_on ? rl_rank(a) : -1;
      if (k < 0 || bursts <= 0) return false;
      m_rl_st[k].push_back(RlState{bursts, cb}); m_rl_stn++;
      return true;
    }
    void pimid_relay_totals(std::array<uint64_t, 5>& v) const override { v[0] += s_rl_rd; v[1] += s_rl_wr; v[2] += s_rl_acts; v[3] += s_rl_state; v[4] += s_rl_yields; }
    bool pimid_timetable(const std::vector<std::array<double, 2>>& phases, int policy, int64_t startClocks) override {   // PIMID (1.14.27)
      if (!m_pimid_bank_parallel || !m_pimid_hdb) return false;
      m_tt.clear();
      for (const auto& p : phases) m_tt.push_back({p[0], p[1]});
      m_tt_policy = policy; m_tt_t0 = m_clk; m_tt_at = m_clk + (Clk_t)startClocks;
      m_tt_wl = m_dram->pimid_timing("nCWL"); if (m_tt_wl < 0) m_tt_wl = 0;
      m_tt_begin = m_tt_end = -1; m_tt_run = m_tt_closed = false; m_tt_edge = true; m_tt_ph = 0; m_tt_pos = m_tt_upos = 0;
      return true;
    }
    bool pimid_timetable_totals(std::array<int64_t, 13>& v) const override {
      if (!m_tt_policy) return false;
      const auto rel = [&](Clk_t t) { return t < 0 ? (int64_t)-1 : (int64_t)(t - m_tt_t0); };
      v = {rel(m_tt_at), rel(m_tt_begin), rel(m_tt_end), (int64_t)s_tt_ran, (int64_t)s_tt_stopped, (int64_t)s_tt_stops, (int64_t)s_tt_overlap, (int64_t)s_tt_wait0,
           (int64_t)s_tt_win_serv, (int64_t)s_tt_all, (int64_t)s_tt_all_serv, (int64_t)(m_tt_end >= 0 ? s_tt_win_reqs : s_tt_reqs), (int64_t)m_tt_ph};
      return true;
    }
    void pimid_hdb_totals(uint64_t& cmds, uint64_t& burstClocks) const override {   // PIMID (1.12.169): the host data bus
      cmds += s_hdb_cmds; burstClocks += s_hdb_cmds * (uint64_t)m_hdb_burst;
    }
    void pimid_hdb_arb_totals(std::array<uint64_t, 12>& v) const override {   // PIMID (1.14.26): host/PE arbitration counters
      v[0] += s_pimid_pe_rd_refused;
      v[1] += s_pimid_pe_wr_refused;
      v[2] += s_pimid_host_wr_refused_q;
      uint64_t rdt = s_hdb_rd_turns, rdc = s_hdb_rd_turn_cmds;
      uint64_t wrt = s_hdb_wr_turns, wrc = s_hdb_wr_turn_cmds;
      if (!m_hdb_wm && m_hdb_turn_rd > 0) { rdt++; rdc += (uint64_t)m_hdb_turn_rd; }
      if (m_hdb_wm && m_hdb_turn_wr > 0)  { wrt++; wrc += (uint64_t)m_hdb_turn_wr; }
      v[3] += rdt; v[4] += rdc;
      v[5] += wrt; v[6] += wrc;
      v[7] += s_pimid_bp_holds;
      v[8] += s_pimid_bp_lapses;
      if (s_pimid_host_rd_max_wait > v[9])  { v[9] = s_pimid_host_rd_max_wait; v[11] = s_pimid_host_rd_max_at; }
      if (s_pimid_host_wr_max_wait > v[10]) v[10] = s_pimid_host_wr_max_wait;
    }
    /* (1.14.22): the column-command probe: v[0] commands, v[1] banks used, v[2] the most commands of one bank, v[3] smallest
     * gap and v[4] smallest 16-command span of one bank, v[5], v[6] the same per rank (chip), v[7] ranks used; the
     * smallest values take the minimum over controllers, the others add (v[2] the maximum) */
    void pimid_col_probe(std::array<int64_t, 8>& v) const override {
      if (!m_pimid_colprobe) return;
      for (const CpUnit& u : m_cp_bank) if (u.n) {
        v[0] += (int64_t)u.n; v[1]++; if ((int64_t)u.n > v[2]) v[2] = (int64_t)u.n;
        if (u.gap < v[3]) v[3] = u.gap;
        if (u.span < v[4]) v[4] = u.span;
      }
      for (const CpUnit& u : m_cp_rank) if (u.n) {
        v[7]++;
        if (u.gap < v[5]) v[5] = u.gap;
        if (u.span < v[6]) v[6] = u.span;
      }
    }
    void pimid_chip_totals(uint64_t& shadowActs, uint64_t& caWaits, uint64_t& caCmds, uint64_t& caActs) const override {   // PIMID 1.12.18; (1.12.151): CA slots
      shadowActs += s_pimid_shadow_acts; caWaits += s_pimid_ca_waits; caCmds += s_pimid_ca_cmds; caActs += s_pimid_ca_acts;
    }
    /* PIMID 1.12.18: the host's share (source_id 1). */
    uint64_t s_pimid_src_hits = 0, s_pimid_src_misses = 0, s_pimid_src_conflicts = 0, s_pimid_src_acts = 0;
    void pimid_src_totals(uint64_t& hits, uint64_t& misses, uint64_t& conflicts, uint64_t& activates) const override {
      hits += s_pimid_src_hits; misses += s_pimid_src_misses; conflicts += s_pimid_src_conflicts; activates += s_pimid_src_acts;
    }
    /* PIMID 1.12.18: requests sent with source_id
     * 2 (device) or 3 (host) were stamped after the ROI end: replayed, not
     * priced. Their row hits / misses / conflicts and activates (hostActs: the
     * source_id 3 share), cumulative. */
    uint64_t s_pimid_out_hits = 0, s_pimid_out_misses = 0, s_pimid_out_conflicts = 0, s_pimid_out_acts = 0, s_pimid_out_hacts = 0;
    void pimid_out_totals(uint64_t& hits, uint64_t& misses, uint64_t& conflicts, uint64_t& activates, uint64_t& hostActs) const override {
      hits += s_pimid_out_hits; misses += s_pimid_out_misses; conflicts += s_pimid_out_conflicts; activates += s_pimid_out_acts; hostActs += s_pimid_out_hacts;
    }

    void update_request_stats(ReqBuffer::iterator& req)
    {
      req->is_stat_updated = true;
      if (req->source_id >= 4) return;   // PIMID 1.12.18: a lockstep shadow copy is not a request of its own

      if (req->type_id == Request::Type::Read) 
      {
        /* PIMID 1.12.18: source_id 1 is the host; the per-core
         * vectors hold get_num_cores() entries (1 for the GEM5 frontend), so
         * an id past them is not indexed. */
        const bool pimid_core = (req->source_id >= 0 && (size_t)req->source_id < s_read_row_hits_per_core.size());
        if (is_row_hit(req)) {
          s_read_row_hits++;
          s_row_hits++;
          if (req->source_id == 1) s_pimid_src_hits++; if (req->source_id >= 2) s_pimid_out_hits++;
          if (pimid_core)
            s_read_row_hits_per_core[req->source_id]++;
        } else if (is_row_open(req)) {
          s_read_row_conflicts++;
          s_row_conflicts++;
          if (req->source_id == 1) s_pimid_src_conflicts++; if (req->source_id >= 2) s_pimid_out_conflicts++;
          if (pimid_core)
            s_read_row_conflicts_per_core[req->source_id]++;
        } else {
          s_read_row_misses++;
          s_row_misses++;
          if (req->source_id == 1) s_pimid_src_misses++; if (req->source_id >= 2) s_pimid_out_misses++;
          if (pimid_core)
            s_read_row_misses_per_core[req->source_id]++;
        } 
      } 
      else if (req->type_id == Request::Type::Write) 
      {
        if (is_row_hit(req)) {
          s_write_row_hits++;
          s_row_hits++;
          if (req->source_id == 1) s_pimid_src_hits++; if (req->source_id >= 2) s_pimid_out_hits++;   // PIMID 1.12.18
        } else if (is_row_open(req)) {
          s_write_row_conflicts++;
          s_row_conflicts++;
          if (req->source_id == 1) s_pimid_src_conflicts++; if (req->source_id >= 2) s_pimid_out_conflicts++;
        } else {
          s_write_row_misses++;
          s_row_misses++;
          if (req->source_id == 1) s_pimid_src_misses++; if (req->source_id >= 2) s_pimid_out_misses++;
        }
      }
    }

    /**
     * @brief    Helper function to serve the completed read requests
     * @details
     * This function is called at the beginning of the tick() function.
     * It checks the pending queue to see if the top request has received data from DRAM.
     * If so, it finishes this request by calling its callback and poping it from the pending queue.
     * PIMID (1.14.26): one read per clock is right for a shared data bus, where no two reads end in the same clock. In
     * bank-parallel mode every bank sends its data to its own element, so every read that has ended is served; through
     * 1.14.25 the rest waited, and a channel's elements together got one column read per clock.
     */
    void serve_completed_reads() {
      while (pending.size()) {
        // Check the first pending request
        auto& req = pending[0];
        if (req.depart > m_clk) break;
        {
          // Request received data from dram
          if (req.depart - req.arrive > 1) {
            // Check if this requests accesses the DRAM or is being forwarded.
            // TODO add the stats back
            s_read_latency += req.depart - req.arrive;
          }

          if (req.callback) {
            // If the request comes from outside (e.g., processor), call its callback
            req.callback(req);
          }
          // Finally, remove this request from the pending queue
          pending.pop_front();
        }
        if (!m_pimid_bank_parallel) break;
      };
    };


    /**
     * @brief    Checks if we need to switch to write mode
     * 
     */
    void set_write_mode() {
      if (!m_is_write_mode) {
        if ((m_write_buffer.size() > m_wr_high_watermark * m_write_buffer.max_size) || m_read_buffer.size() == 0) {
          m_is_write_mode = true;
        }
      } else {
        if ((m_write_buffer.size() < m_wr_low_watermark * m_write_buffer.max_size) && m_read_buffer.size() != 0) {
          m_is_write_mode = false;
        }
      }
    };


    /**
     * @brief    Helper function to find a request to schedule from the buffers.
     * 
     */
    bool schedule_request(ReqBuffer::iterator& req_it, ReqBuffer*& req_buffer) {
      bool request_found = false;
      // 2.1    First, check the act buffer to serve requests that are already activating (avoid useless ACTs)
      if (req_it= m_scheduler->get_best_request(m_active_buffer); req_it != m_active_buffer.end()) {
        if (pimid_ready(req_it->command, req_it->addr_vec)) {
          request_found = true;
          req_buffer = &m_active_buffer;
        }
      }

      // 2.2    If no requests can be scheduled from the act buffer, check the rest of the buffers
      if (!request_found) {
        // 2.2.1    We first check the priority buffer to prioritize e.g., maintenance requests
        if (m_priority_buffer.size() != 0) {
          req_buffer = &m_priority_buffer;
          req_it = m_priority_buffer.begin();
          req_it->command = m_dram->get_preq_command(req_it->final_command, req_it->addr_vec);
          
          if (req_it->final_command == m_pum_ref_cmd && pum_any_held(req_it->addr_vec)) {
            /* (1.14.19) leave the refresh queued; serve other traffic */
          } else {
            request_found = pimid_ready(req_it->command, req_it->addr_vec);
            if (!request_found && !(m_ref_holds_rank && req_it->addr_vec.size() > 1 && req_it->addr_vec[1] >= 0)) return false;
            if (!request_found) {
              /* PIMID (1.14.27): the refresh waits for its rank's banks; the other ranks go on, ready requests first, then
               * the oldest (the scheduler's own rule) */
              const int held = req_it->addr_vec[1];
              set_write_mode();
              auto& buffer = m_is_write_mode ? m_write_buffer : m_read_buffer;
              auto best = buffer.end();
              for (auto it = buffer.begin(); it != buffer.end(); ++it) {
                if (it->addr_vec[1] == held) continue;
                it->command = m_dram->get_preq_command(it->final_command, it->addr_vec);
                if (!pimid_ready(it->command, it->addr_vec)) continue;
                if (best == buffer.end() || it->arrive < best->arrive) best = it;
              }
              if (best == buffer.end()) return false;
              req_it = best; req_buffer = &buffer; request_found = true;
            }
          }
        }

        // 2.2.1    If no request to be scheduled in the priority buffer, check the read and write buffers.
        if (!request_found) {
          // Query the write policy to decide which buffer to serve
          set_write_mode();
          auto& buffer = m_is_write_mode ? m_write_buffer : m_read_buffer;
          if (req_it = m_scheduler->get_best_request(buffer); req_it != buffer.end()) {
            request_found = pimid_ready(req_it->command, req_it->addr_vec);
            req_buffer = &buffer;
          }
        }
      }

      // 2.3 If we find a request to schedule, we need to check if it will close an opened row in the active buffer.
      if (request_found) {
        if (m_dram->m_command_meta(req_it->command).is_closing) {
          auto& rowgroup = req_it->addr_vec;
          for (auto _it = m_active_buffer.begin(); _it != m_active_buffer.end(); _it++) {
            auto& _it_rowgroup = _it->addr_vec;
            bool is_matching = true;
            for (int i = 0; i < m_bank_addr_idx + 1 ; i++) {
              if (_it_rowgroup[i] != rowgroup[i] && _it_rowgroup[i] != -1 && rowgroup[i] != -1) {
                is_matching = false;
                break;
              }
            }
            if (is_matching) {
              request_found = false;
              break;
            }
          }
        }
      }

      return request_found;
    }

    void finalize() override {
      s_avg_read_latency = (float) s_read_latency / (float) s_num_read_reqs;

      s_queue_len_avg = (float) s_queue_len / (float) m_clk;
      s_read_queue_len_avg = (float) s_read_queue_len / (float) m_clk;
      s_write_queue_len_avg = (float) s_write_queue_len / (float) m_clk;
      s_priority_queue_len_avg = (float) s_priority_queue_len / (float) m_clk;

      return;
    }

};
  
}   // namespace Ramulator
