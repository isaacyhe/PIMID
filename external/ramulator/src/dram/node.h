#ifndef RAMULATOR_DRAM_NODE_H
#define RAMULATOR_DRAM_NODE_H

#include <algorithm>
#include <vector>
#include <map>
#include <deque>
#include <functional>
#include <concepts>

#include "base/type.h"
#include "dram/spec.h"

namespace Ramulator {

class IDRAM;

/* PIMID (1.14.19): a type-erased handle on one device node, for the PuM bank
 * occupancy.  The replay pokes a bank through it without knowing the
 * technology's node type: update_timing inserts an activation into the node's
 * own timing history (tRRD, tRC, the activation window) while leaving the
 * ordinary row state alone; hold raises the node's own command-ready clocks,
 * the state Ramulator's scheduler checks. */
struct PimidReadyCauses {   // (1.14.19) ready clocks by constraining rule
    Clk_t bank = -1;
    Clk_t pre = -1;
    Clk_t trrd = -1;
    Clk_t refresh = -1;
};

struct IDRAMNode {
    virtual ~IDRAMNode() {}
    virtual void pimid_update_timing(int command, const AddrVec_t& addr_vec, Clk_t clk) = 0;
    /* (1.14.19) the same history update without the four-activate window's
     * constraints: the PuM ledger carries the window for a PuM primitive, so
     * the part's own window must not hold it a second time. */
    virtual void pimid_update_timing_nowin(int command, const AddrVec_t& addr_vec, Clk_t clk) = 0;
    /* (1.14.19) the same, stopping above `skip_level`: a per-subarray PuM
     * activation enters the rank and bank-group history (tRRD) but not the
     * bank's, whose tRC would then hold ordinary ACTs in other subarrays. */
    virtual void pimid_update_timing_nowin_above(int command, const AddrVec_t& addr_vec, Clk_t clk, int skip_level) = 0;
    /* (1.14.19) the row a bank node has open (-1 = none). */
    virtual int pimid_open_row() = 0;
    virtual Clk_t pimid_ready_at_other(int command, const AddrVec_t& addr_vec) = 0;   // (1.14.19)
    virtual void pimid_ready_causes(int command, const AddrVec_t& addr_vec, int stop_level, PimidReadyCauses& out) = 0;   // (1.14.19)
    virtual void pimid_hold(Clk_t all_until, Clk_t act_until, int act_cmd) = 0;
    virtual IDRAMNode* pimid_child(int id) = 0;
};

template<typename T>
concept IsDRAMSpec = requires(T t) { 
  typename T::Node; 
};

// CRTP class defnition is not complete, so we cannot have something nice like:
// template<typename T>
// concept IsDRAMSpec = std::is_base_of_v<IDRAM, T> && requires(T t) { 
//   typename T::Node; 
// };


/**
 * @brief     CRTP-ish (?) base class of a DRAM Device Node
 * 
 */
template<IsDRAMSpec T>
struct DRAMNodeBase : public IDRAMNode {
    using NodeType = typename T::Node;
    NodeType* m_parent_node = nullptr;
    std::vector<NodeType*> m_child_nodes;

    T* m_spec = nullptr;

    int m_level = -1;      // The level of this node in the organization hierarchy
    int m_node_id = -1;    // The id of this node at this level
    int m_size = -1;       // The size of the node (e.g., how many rows in a bank)

    int m_state = -1;      // The state of the node
    /* PIMID (1.12.229): the updates of this channel's nodes, counted at the channel (the root): every state and timing
     * change of a node goes through update_states / update_timing called at the channel, so while the count is
     * unchanged no node of the channel has changed (FRFCFS keeps each request's prerequisite command and ready clock
     * with it while the count holds) */
    uint64_t m_pimid_ver = 0;

    std::vector<Clk_t> m_cmd_ready_clk;             // The next cycle that each command can be issued again at this level
    std::vector<std::deque<Clk_t>> m_cmd_history;   // Issue-history of each command at this level
    /* PIMID (1.12.273): m_cmd_ready_clk by source -- the activation window's constraints (window > 1: the four-activate
     * window, tFAW) and every other constraint; m_cmd_ready_clk is the larger of the two. Read by pimid_window_probe
     * only (the activation-window report): the timing is unchanged. */
    std::vector<Clk_t> m_pimid_win_ready;
    std::vector<Clk_t> m_pimid_oth_ready;
    std::vector<Clk_t> m_pimid_oth_bank;
    std::vector<Clk_t> m_pimid_oth_pre;
    std::vector<Clk_t> m_pimid_oth_trrd;
    std::vector<Clk_t> m_pimid_oth_ref;
    int m_pimid_bank_level = -1;
    int m_pimid_act_cmd = -1;

    using RowId_t = int;
    using RowState_t = int;
    std::map<RowId_t, RowState_t> m_row_state;  // The state of the rows, if I am a bank-ish node

    DRAMNodeBase(T* spec, NodeType* parent, int level, int id):
    m_spec(spec), m_parent_node(parent), m_level(level), m_node_id(id) {
      int num_cmds = T::m_commands.size();
      m_cmd_ready_clk.resize(num_cmds, -1);
      m_cmd_history.resize(num_cmds);
      m_pimid_win_ready.resize(num_cmds, -1);   // PIMID (1.12.273)
      m_pimid_oth_ready.resize(num_cmds, -1);
      m_pimid_oth_bank.resize(num_cmds, -1);
      m_pimid_oth_pre.resize(num_cmds, -1);
      m_pimid_oth_trrd.resize(num_cmds, -1);
      m_pimid_oth_ref.resize(num_cmds, -1);
      m_pimid_bank_level = m_spec->pimid_level("bank");
      m_pimid_act_cmd = m_spec->pimid_act_command();
      for (int cmd = 0; cmd < num_cmds; cmd++) {
        int window = 0;
        for (const auto& t : spec->m_timing_cons[level][cmd]) {
          window = std::max(window, t.window);
        }
        if (window != 0) {
          m_cmd_history[cmd].resize(window, -1);
        } else {
          m_cmd_history[cmd].clear();
        }
      }

      m_state = spec->m_init_states[m_level];

      // PIMID (1.14.19): a channel root registers itself with its DRAM, the
      // handle the PuM bank occupancy walks the hierarchy through.
      if (!parent) m_spec->pimid_add_root(this);

      // Recursively construct next levels
      int next_level = level + 1;
      int last_level = T::m_levels["row"];
      if (next_level == last_level) {
        return;
      } else {
        int next_level_size = m_spec->m_organization.count[next_level];
        if (next_level_size == 0) {
          return;
        } else {
          for (int i = 0; i < next_level_size; i++) {
            NodeType* child = new NodeType(spec, static_cast<NodeType*>(this), next_level, i);
            static_cast<NodeType*>(this)->m_child_nodes.push_back(child);
          }
        }
      }
    };

    void update_states(int command, const AddrVec_t& addr_vec, Clk_t clk) {
      if (!m_parent_node) m_pimid_ver++;   // PIMID (1.12.229)
      int child_id = addr_vec[m_level+1];
      if (m_spec->m_actions[m_level][command]) {
        // update the state machine at this level
        m_spec->m_actions[m_level][command](static_cast<NodeType*>(this), command, child_id, clk); 
      }
      if (m_level == m_spec->m_command_scopes[command] || !m_child_nodes.size()) {
        // stop recursion: updated all levels
        return; 
      }
      // recursively update child nodes
      if (child_id == -1) {
        for (auto child : m_child_nodes) {
          child->update_states(command, addr_vec, clk);
        }
      } else {
        m_child_nodes[child_id]->update_states(command, addr_vec, clk);
      }
    };

    void update_powers(int command, const AddrVec_t& addr_vec, Clk_t clk) {
      if (!m_spec->m_drampower_enable)
        return;

      int child_id = addr_vec[m_level+1];
      if (m_spec->m_powers[m_level][command]) {
        // update the power model at this level
        m_spec->m_powers[m_level][command](static_cast<NodeType*>(this), command, addr_vec, clk);
      }
      if (m_level == m_spec->m_command_scopes[command] || !m_child_nodes.size()) {
        // stop recursion: updated all levels
        return; 
      }
      // recursively update child nodes
      if (child_id == -1){
        for (auto child : m_child_nodes) {
          child->update_powers(command, addr_vec, clk);
        }
      } else {
        m_child_nodes[child_id]->update_powers(command, addr_vec, clk);
      }
    };

    /* (1.14.19) record a non-window constraint's ready clock and attribute it
     * to the rule that produced it: refresh, precharge (PRE/PREsb/PREA),
     * above-bank ACT->ACT (tRRD), or bank-level (tRC, RDA/WRA). */
    void pimid_note_oth(int prec_cmd, int foll_cmd, Clk_t future) {
      m_pimid_oth_ready[foll_cmd] = std::max(m_pimid_oth_ready[foll_cmd], future);
      const auto& pm = m_spec->m_command_meta[prec_cmd];
      if (pm.is_refreshing) {
        m_pimid_oth_ref[foll_cmd] = std::max(m_pimid_oth_ref[foll_cmd], future);
      } else if (pm.is_closing && !pm.is_accessing) {
        m_pimid_oth_pre[foll_cmd] = std::max(m_pimid_oth_pre[foll_cmd], future);
      } else if ((m_pimid_bank_level < 0 || m_level < m_pimid_bank_level) &&
                 (pm.is_opening || prec_cmd == m_pimid_act_cmd)) {
        m_pimid_oth_trrd[foll_cmd] = std::max(m_pimid_oth_trrd[foll_cmd], future);
      } else {
        m_pimid_oth_bank[foll_cmd] = std::max(m_pimid_oth_bank[foll_cmd], future);
      }
    }

    /* (1.14.19) `skip_window`: the four-activate constraints (window > 1) are
     * not applied to the ready clocks, while the issue history is still kept
     * (the part's tRRD reads it).  The PuM side calls the skip_window form
     * because its token ledger is the one activation window for a primitive. */
    void update_timing_impl(int command, const AddrVec_t& addr_vec, Clk_t clk, bool skip_window, int skip_level = -1) {
      if (!m_parent_node) m_pimid_ver++;   // PIMID (1.12.229)
      if (skip_level >= 0 && m_level == skip_level) return;   // (1.14.19): stop above the skipped level
      /************************************************
       *         Update Sibling Node Timing
       ***********************************************/
      if (m_node_id != addr_vec[m_level] && addr_vec[m_level] != -1) {
        for (const auto& t : m_spec->m_timing_cons[m_level][command]) {
          if (!t.sibling) {
            // not sibling timing parameter
            continue; 
          }
          if (skip_window && t.window > 1) continue;
          /* (1.14.22) a sibling rule the replay marked as not binding inside a group of siblings (the chips of one DIMM
           * rank, each a Ramulator rank: they share no rank switch) skips the siblings of the target's own group */
          if (t.pimid_group > 1 && m_node_id / t.pimid_group == addr_vec[m_level] / t.pimid_group) continue;

          // update earliest schedulable time of every command
          Clk_t future = clk + t.val;
          m_cmd_ready_clk[t.cmd] = std::max(m_cmd_ready_clk[t.cmd], future);
          pimid_note_oth(command, t.cmd, future);   // (1.14.19) sibling timings always update ready + cause clocks
        }
        // stop recursion
        return;
      }

      /************************************************
       *          Update Target Node Timing
       ***********************************************/
      // Update history
      if (m_cmd_history[command].size()) {
        m_cmd_history[command].pop_back();
        m_cmd_history[command].push_front(clk); 
      }

      for (const auto& t : m_spec->m_timing_cons[m_level][command]) {
        if (t.sibling) {
          continue; 
        }
        if (skip_window && t.window > 1) continue;

        // Get the oldest history
        Clk_t past = m_cmd_history[command][t.window-1];
        if (past < 0) {
          // not enough history
          continue; 
        }

        // update earliest schedulable time of every command
        Clk_t future = past + t.val;
        m_cmd_ready_clk[t.cmd] = std::max(m_cmd_ready_clk[t.cmd], future);
        if (t.window > 1) m_pimid_win_ready[t.cmd] = std::max(m_pimid_win_ready[t.cmd], future);   // PIMID (1.12.273)
        else              pimid_note_oth(command, t.cmd, future);
      }

      if (!m_child_nodes.size()) {
        // stop recursion: updated all levels
        return; 
      }

      // recursively update all of my children
      for (auto child : m_child_nodes) {
        child->update_timing_impl(command, addr_vec, clk, skip_window, skip_level);
      }
    };
    void update_timing(int command, const AddrVec_t& addr_vec, Clk_t clk) {
      update_timing_impl(command, addr_vec, clk, false);
    };

    int get_preq_command(int command, const AddrVec_t& addr_vec, Clk_t m_clk) {
      int child_id = addr_vec[m_level + 1];
      if (m_spec->m_preqs[m_level][command]) {
        int preq_cmd = m_spec->m_preqs[m_level][command](static_cast<NodeType*>(this), command, addr_vec, m_clk);
        if (preq_cmd != -1) {
          // stop recursion: there is a prerequisite at this level
          return preq_cmd; 
        }
      }

      if (!m_child_nodes.size()) {
        // stop recursion: there were no prequisites at any level
        return command; 
      }

      // recursively get_preq_command at my child
      return m_child_nodes[child_id]->get_preq_command(command, addr_vec, m_clk);
    };

    /* PIMID (1.12.127): the largest ready clock (-1 = none) on the nodes check_ready(command, addr_vec, clk) visits, so
     * check_ready passes exactly when clk >= ready_at(...). Ready clocks only grow (update_timing takes the max). */
    Clk_t ready_at(int command, const AddrVec_t& addr_vec) {
      Clk_t r = m_cmd_ready_clk[command];
      int child_id = addr_vec[m_level+1];
      if (m_level == m_spec->m_command_scopes[command] || !m_child_nodes.size()) {
        return r;
      }
      if (child_id == -1) {
        for (auto child : m_child_nodes) r = std::max(r, child->ready_at(command, addr_vec));
        return r;
      }
      return std::max(r, m_child_nodes[child_id]->ready_at(command, addr_vec));
    };

    /* (1.14.19) the same path with only the non-window constraints (the ready
     * clocks update_timing writes for t.window <= 1, and a bank hold): a PuM
     * primitive uses this for its activation, because the activation window it
     * joins is the PuM ledger, not the part's fixed four-entry window. */
    Clk_t pimid_ready_at_other(int command, const AddrVec_t& addr_vec) override {
      Clk_t r = m_pimid_oth_ready[command];
      int child_id = addr_vec[m_level+1];
      if (m_level == m_spec->m_command_scopes[command] || !m_child_nodes.size()) {
        return r;
      }
      if (child_id == -1) {
        for (auto child : m_child_nodes) r = std::max(r, child->pimid_ready_at_other(command, addr_vec));
        return r;
      }
      return std::max(r, m_child_nodes[child_id]->pimid_ready_at_other(command, addr_vec));
    };
    void pimid_ready_causes(int command, const AddrVec_t& addr_vec, int stop_level, PimidReadyCauses& out) override {
      if (stop_level >= 0 && m_level >= stop_level) return;
      out.bank = std::max(out.bank, m_pimid_oth_bank[command]);
      out.pre = std::max(out.pre, m_pimid_oth_pre[command]);
      out.trrd = std::max(out.trrd, m_pimid_oth_trrd[command]);
      out.refresh = std::max(out.refresh, m_pimid_oth_ref[command]);
      int child_id = (m_level + 1 < (int)addr_vec.size()) ? addr_vec[m_level + 1] : -1;
      if (m_level == m_spec->m_command_scopes[command] || !m_child_nodes.size()) return;
      if (child_id == -1) {
        for (auto child : m_child_nodes) child->pimid_ready_causes(command, addr_vec, stop_level, out);
        return;
      }
      m_child_nodes[child_id]->pimid_ready_causes(command, addr_vec, stop_level, out);
    };

    /* PIMID (1.12.273): the activation-window probe, on the nodes check_ready(command, addr_vec, clk) visits: the latest
     * ready clock from the window constraints (win) and from every other constraint (oth); whether a window
     * constraint ending at command is kept there (has); whether issuing command at clk would break a window (brk: the
     * window's oldest entry plus its latency still ahead -- check_ready forbids it, so this stays false). Reads only.
     * (1.12.286): wlv takes the deepest level on the path that keeps such a constraint: the window's unit is the node there. */
    void pimid_window_probe(int command, const AddrVec_t& addr_vec, Clk_t clk, Clk_t& win, Clk_t& oth, bool& has, bool& brk, int& wlv) {
      win = std::max(win, m_pimid_win_ready[command]);
      oth = std::max(oth, m_pimid_oth_ready[command]);
      const int ncmd = (int)m_spec->m_timing_cons[m_level].size();
      for (int p = 0; p < ncmd; p++) {
        for (const auto& t : m_spec->m_timing_cons[m_level][p]) {
          if (t.sibling || t.window <= 1 || t.cmd != command) continue;
          has = true;
          if (m_level > wlv) wlv = m_level;   // PIMID (1.12.286)
          if ((int)m_cmd_history[p].size() < t.window) continue;
          const Clk_t past = m_cmd_history[p][t.window-1];
          if (past >= 0 && clk < past + t.val) brk = true;
        }
      }
      int child_id = addr_vec[m_level+1];
      if (m_level == m_spec->m_command_scopes[command] || !m_child_nodes.size()) return;
      if (child_id == -1) {
        for (auto child : m_child_nodes) child->pimid_window_probe(command, addr_vec, clk, win, oth, has, brk, wlv);
        return;
      }
      m_child_nodes[child_id]->pimid_window_probe(command, addr_vec, clk, win, oth, has, brk, wlv);
    };

    bool check_ready(int command, const AddrVec_t& addr_vec, Clk_t clk) {
      if (m_cmd_ready_clk[command] != -1 && clk < m_cmd_ready_clk[command]) {
        // stop recursion: the check failed at this level
        return false; 
      }

      int child_id = addr_vec[m_level+1];
      if (m_level == m_spec->m_command_scopes[command] || !m_child_nodes.size()) {
        // stop recursion: the check passed at all levels
        return true; 
      }

      if (child_id == -1) {
        // if it is a same bank command, recurse all children in rank level
        bool ready = true;
        for (auto child : m_child_nodes) {
          ready = ready && child->check_ready(command, addr_vec, clk);
        }
        return ready;
      } else {
        // recursively check my child
        return m_child_nodes[child_id]->check_ready(command, addr_vec, clk);
      }
    };

    bool check_rowbuffer_hit(int command, const AddrVec_t& addr_vec, Clk_t m_clk) {
      // TODO: Optimize this by just checking the bank-levels? Have a dedicated bank structure?
      int child_id = addr_vec[m_level+1];
      if (m_spec->m_rowhits[m_level][command]) {
        // stop recursion: there is a row hit at this level
        return m_spec->m_rowhits[m_level][command](static_cast<NodeType*>(this), command, child_id, m_clk);  
      }

      if (!m_child_nodes.size()) {
        // stop recursion: there were no row hits at any level
        return false; 
      }

      // recursively check for row hits at my child
      return m_child_nodes[child_id]->check_rowbuffer_hit(command, addr_vec, m_clk);
    };    
    
    bool check_node_open(int command, const AddrVec_t& addr_vec, Clk_t m_clk) {

      int child_id = addr_vec[m_level+1];
      if (m_spec->m_rowopens[m_level][command])
        // stop recursion: there is a row open at this level
        return m_spec->m_rowopens[m_level][command](static_cast<NodeType*>(this), command, child_id, m_clk);  

      if (!m_child_nodes.size())
        // stop recursion: there were no row hits at any level
        return false; 

      // recursively check for row hits at my child
      return m_child_nodes[child_id]->check_node_open(command, addr_vec, m_clk);
    }

    /* PIMID (1.14.19): the PuM overlay, on Ramulator's own node state.  The
     * timing-only activation inserts the command into m_cmd_history and moves
     * the ready clocks exactly as update_timing does, but without the state
     * machine change: a multi-row activation is one bank occupancy, not one
     * open row.  hold sets every command's ready clock at this node, so the
     * scheduler's own check_ready holds a later request to the bank; ACT keeps
     * the part's tRC after the occupancy. */
    void pimid_update_timing(int command, const AddrVec_t& addr_vec, Clk_t clk) override {
      update_timing(command, addr_vec, clk);
    }
    void pimid_update_timing_nowin(int command, const AddrVec_t& addr_vec, Clk_t clk) override {
      update_timing_impl(command, addr_vec, clk, true);
    }
    void pimid_update_timing_nowin_above(int command, const AddrVec_t& addr_vec, Clk_t clk, int skip_level) override {
      update_timing_impl(command, addr_vec, clk, true, skip_level);
    }
    int pimid_open_row() override {
      return m_row_state.empty() ? -1 : m_row_state.begin()->first;
    }
    void pimid_hold(Clk_t all_until, Clk_t act_until, int act_cmd) override {
      for (size_t c = 0; c < m_cmd_ready_clk.size(); c++) {
        m_cmd_ready_clk[c] = std::max(m_cmd_ready_clk[c], all_until);
        m_pimid_oth_ready[c] = std::max(m_pimid_oth_ready[c], all_until);
        m_pimid_oth_bank[c] = std::max(m_pimid_oth_bank[c], all_until);
      }
      if (act_cmd >= 0 && act_cmd < (int)m_cmd_ready_clk.size()) {
        m_cmd_ready_clk[act_cmd] = std::max(m_cmd_ready_clk[act_cmd], act_until);
        m_pimid_oth_ready[act_cmd] = std::max(m_pimid_oth_ready[act_cmd], act_until);
        m_pimid_oth_bank[act_cmd] = std::max(m_pimid_oth_bank[act_cmd], act_until);
      }
    }
    IDRAMNode* pimid_child(int id) override {
      if (id < 0 || id >= (int)m_child_nodes.size()) return nullptr;
      return m_child_nodes[id];
    }
};

template<class T>
using ActionFunc_t = std::function<void(typename T::Node* node, int cmd, int target_id, Clk_t clk)>;
template<class T>
using PreqFunc_t   = std::function<int (typename T::Node* node, int cmd, const AddrVec_t& addr_vec, Clk_t clk)>;
template<class T>
using RowhitFunc_t = std::function<bool(typename T::Node* node, int cmd, int target_id, Clk_t clk)>;
template<class T>
using RowopenFunc_t = std::function<bool(typename T::Node* node, int cmd, int target_id, Clk_t clk)>;
template<class T>
using PowerFunc_t = std::function<void(typename T::Node* node, int cmd, const AddrVec_t& addr_vec, Clk_t clk)>;

template<typename T>
using FuncMatrix = std::vector<std::vector<T>>;

// TODO: Enable easy syntax for FuncMatrix lookup
// template<typename T, int N, int M>
// class FuncMatrix : public std::array<std::array<T, M>, N> {

// };

}        // namespace Ramulator

#endif   // RAMULATOR_DRAM_NODE_H
