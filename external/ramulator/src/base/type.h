#ifndef     RAMULATOR_BASE_TYPE_H
#define     RAMULATOR_BASE_TYPE_H

#include <vector>
#include <unordered_map>
#include <string>
#include <type_traits>


namespace Ramulator {

using Clk_t     = int64_t;            // Clock cycle
using Addr_t    = int64_t;            // Plain address as seen by the OS
using AddrVec_t = std::vector<int>;   // Device address vector as is sent to the device from the controller

template<typename T>
using Registry_t = std::unordered_map<std::string, T>;

/* (1.14.19) why a PuM primitive could not start at the replay's tick.  The
 * replay books each waiting tick to the cause whose constraint ends last; on
 * a tie the order here is the tie-break (refresh first, window last).  A
 * power-down exit is its own cause: it is the part's tXP, not a refresh. */
enum PumWaitCause : int {
  PUM_WAIT_NONE = 0,
  PUM_WAIT_REFRESH = 1,   // a refresh due, queued or in progress
  PUM_WAIT_PD = 2,        // a power-down exit (the part's tXP)
  PUM_WAIT_PRE = 3,       // closing an open row
  PUM_WAIT_BANK = 4,      // the bank's ready clocks or tRC
  PUM_WAIT_TRRD = 5,      // the part's tRRD from an earlier activation
  PUM_WAIT_WINDOW = 6,    // the shared activation-token ledger
  PUM_WAIT_CAUSE_COUNT = 7
};

// From WG21 P2098R1 Proposing std::is_specialization_of
template<class T, template<class...> class Primary>
struct is_specialization_of : std::false_type {};

template<template<class...> class Primary, class... Args>
struct is_specialization_of<Primary<Args...>, Primary> : std::true_type {};

template< class T, template<class...> class Primary>
inline constexpr bool is_specialization_of_v = is_specialization_of<T, Primary>::value;

}        // namespace Ramulator


#endif   // RAMULATOR_BASE_TYPE_H
