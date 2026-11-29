#!/bin/bash
# Native side of the kernel event-cost calibration: runs pimid-calib on the machine a profile is fitted against and
# records the machine. Nothing here needs root, and no system setting is read for writing or changed: the machine is
# measured as it is.
#
# usage: run_native.sh OUTDIR [--bin PATH] [--runs N] [--reps N] [--groups LIST] [--cpus LIST] [--threads LIST]
#   OUTDIR    created; gets machine.txt, machine.json, one log per group and run (<group>_<run>.log), progress.txt
#   --bin     the pimid-calib binary (default: build/pimid-calib next to this script)
#   --runs    separate invocations per group (default 3): the run-to-run spread
#   --reps    samples per row inside one invocation (default: the program's, 15)
#   --groups  default entry,fault,fork,mm,shoot,mem,memcold,tlb,hw,move,tick (move runs only with two NUMA nodes)
#   --cpus    CPUs to use, the measured one first (default: chosen below)
#   --threads helper-thread counts of the shootdown group (default 1,3,7, limited by the CPUs chosen)
#   --clock   hold (default): every CPU the suite uses runs at its highest clock while the suite's tasks are there
#             (pimid-calib --uclamp 1024: a utilization clamp, no privilege needed, idle states unchanged); governor: the
#             cpufreq governor's own choice (--uclamp 0). With the governor's choice a CPU that mostly waits, such as
#             the pipex peer, may run at its lowest clock, so cross-CPU rows then depend on the governor's state.
#             pipex records the clock each side ran at right after its wake-ups (aux peer_ghz_after_wake,
#             self_ghz_after_wake).
# CPU choice (default): physical cores (first hardware thread of each) of the socket of CPU 0, in the last-level-cache
# domain that does not hold CPU 0 when the socket has several, else starting at the third core; the measured thread
# runs on the first, helpers on the next ones; memory is bound to that socket's node with numactl when it exists.
# Parse with: python3 calib_results.py native OUTDIR > results.json
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: run_native.sh OUTDIR [options]}; shift
BIN=$HERE/build/pimid-calib; RUNS=3; REPS=; GRPS=entry,fault,fork,mm,shoot,mem,memcold,tlb,hw,move,tick; CPUS=; THREADS=1,3,7; CLOCK=hold
while [ $# -gt 0 ]; do
  case $1 in
    --bin) BIN=$2; shift 2;; --runs) RUNS=$2; shift 2;; --reps) REPS=$2; shift 2;; --groups) GRPS=$2; shift 2;;
    --cpus) CPUS=$2; shift 2;; --threads) THREADS=$2; shift 2;; --clock) CLOCK=$2; shift 2;;
    *) echo "run_native.sh: unknown option $1" >&2; exit 2;;
  esac
done
[ -x "$BIN" ] || { echo "run_native.sh: no binary $BIN (build it with make -C $HERE)" >&2; exit 2; }
case $CLOCK in hold) UCLAMP=1024;; governor) UCLAMP=0;; *) echo "run_native.sh: --clock hold|governor" >&2; exit 2;; esac
mkdir -p "$O"
log() { echo "$(date +%T) $*" >> "$O/progress.txt"; }

if [ -z "$CPUS" ]; then
CPUS=$(python3 -I - <<'EOF'
import os, glob
def rd(p):
    try: return open(p).read().strip()
    except OSError: return ""
def cl(s):
    out = []
    for part in s.split(","):
        if "-" in part: a, b = part.split("-"); out += list(range(int(a), int(b) + 1))
        elif part: out.append(int(part))
    return out
al = sorted(os.sched_getaffinity(0))
cpu = lambda c, f: rd("/sys/devices/system/cpu/cpu%d/%s" % (c, f))
first = [c for c in al if (cl(cpu(c, "topology/thread_siblings_list")) or [c])[0] == c]
pkg0 = cpu(0, "topology/physical_package_id")
sock = [c for c in first if cpu(c, "topology/physical_package_id") == pkg0]
l3 = lambda c: cpu(c, "cache/index3/shared_cpu_list")
doms = []
for c in sock:
    if l3(c) not in doms: doms.append(l3(c))
if len(doms) > 1:
    other = [d for d in doms if d != l3(0)]
    pick = [c for c in sock if l3(c) == other[0]]
    pick += [c for c in sock if c not in pick]      # helpers beyond that domain, if it has fewer than 8 cores
else:
    pick = sock[2:] + sock[:2] if len(sock) > 2 else sock
print(",".join(map(str, pick[:8])))
EOF
)
fi
C1=${CPUS%%,*}
NODE=$(basename "$(ls -d /sys/devices/system/cpu/cpu$C1/node[0-9]* 2>/dev/null | head -1)" | sed 's/node//'); NODE=${NODE:-0}
MB=""; command -v numactl > /dev/null && MB="numactl --membind=$NODE"
NNODES=$(ls -d /sys/devices/system/node/node[0-9]* 2>/dev/null | wc -l)
OTHER=""
for n in /sys/devices/system/node/node[0-9]*; do
  k=${n##*node}; [ "$k" = "$NODE" ] && continue
  [ -n "$(cat $n/cpulist 2>/dev/null)" ] && grep -q "MemTotal: *[1-9]" $n/meminfo 2>/dev/null && { OTHER=$k; break; }
done

# ---- the machine record (read only)
{
  echo "host $(hostname -s)"; echo "date $(date -Is)"
  echo "slurm_job ${SLURM_JOB_ID:-none} partition ${SLURM_JOB_PARTITION:-none}"
  if [ -n "${SLURM_JOB_ID:-}" ]; then scontrol show job "$SLURM_JOB_ID" 2>/dev/null | grep -o -E "OverSubscribe=[A-Z]+|NumCPUs=[0-9]+|NumNodes=[0-9]+" | tr '\n' ' '; echo; fi
  echo "kernel $(uname -r)"; echo "kernel_version $(uname -v)"; echo "cmdline $(cat /proc/cmdline)"
  echo "cpu_model $(grep -m1 '^model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//')"
  echo "cpu_family $(grep -m1 '^cpu family' /proc/cpuinfo | cut -d: -f2- | tr -d ' ') model $(grep -m1 '^model[[:space:]]*:' /proc/cpuinfo | cut -d: -f2- | tr -d ' ') stepping $(grep -m1 '^stepping' /proc/cpuinfo | cut -d: -f2- | tr -d ' ')"
  echo "microcode $(grep -m1 '^microcode' /proc/cpuinfo | cut -d: -f2- | tr -d ' ')"
  for f in /sys/devices/system/cpu/vulnerabilities/*; do echo "vuln $(basename $f): $(cat $f)"; done
  echo "flags_of_interest $(grep -m1 '^flags' /proc/cpuinfo | tr ' ' '\n' | grep -x -E 'pti|pcid|invpcid|ibrs|ibpb|stibp|ibrs_enhanced|md_clear|erms|fsrm|rep_good|la57|pge|smap|smep|invlpgb|avx512f|amx_tile|xsaves|xsavec|xsaveopt|x2apic|tsc_deadline_timer|nonstop_tsc|constant_tsc|arch_capabilities|flush_l1d|user_shstk|ibt' | tr '\n' ' ')"
  echo "smt_control $(cat /sys/devices/system/cpu/smt/control 2>/dev/null) smt_active $(cat /sys/devices/system/cpu/smt/active 2>/dev/null)"
  echo "boost $(cat /sys/devices/system/cpu/cpufreq/boost 2>/dev/null) intel_no_turbo $(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null) intel_pstate $(cat /sys/devices/system/cpu/intel_pstate/status 2>/dev/null) amd_pstate $(cat /sys/devices/system/cpu/amd_pstate/status 2>/dev/null)"
  for c in 0 $(echo $CPUS | tr , ' '); do
    d=/sys/devices/system/cpu/cpu$c
    echo "cpu$c pkg $(cat $d/topology/physical_package_id) core $(cat $d/topology/core_id) siblings $(cat $d/topology/thread_siblings_list) l3 $(cat $d/cache/index3/shared_cpu_list 2>/dev/null) l3_size $(cat $d/cache/index3/size 2>/dev/null) governor $(cat $d/cpufreq/scaling_governor 2>/dev/null) driver $(cat $d/cpufreq/scaling_driver 2>/dev/null) epp $(cat $d/cpufreq/energy_performance_preference 2>/dev/null) min_khz $(cat $d/cpufreq/scaling_min_freq 2>/dev/null) max_khz $(cat $d/cpufreq/scaling_max_freq 2>/dev/null) hw_max_khz $(cat $d/cpufreq/cpuinfo_max_freq 2>/dev/null) cur_khz $(cat $d/cpufreq/scaling_cur_freq 2>/dev/null)"
  done
  for s in /sys/devices/system/cpu/cpu$C1/cpuidle/state*; do [ -e $s/name ] && echo "cpuidle $(basename $s) $(cat $s/name) exit_latency_us $(cat $s/latency) disabled $(cat $s/disable)"; done
  echo "numa_nodes $(cat /sys/devices/system/node/online 2>/dev/null)"
  for n in /sys/devices/system/node/node[0-9]*; do echo "$(basename $n) cpus $(cat $n/cpulist) $(grep -E 'MemTotal' $n/meminfo | tr -s ' ' | cut -d' ' -f3-5) distance $(cat $n/distance)"; done
  echo "lscpu_begin"; lscpu | grep -v '^Flags'; echo "lscpu_end"
  echo "thp $(cat /sys/kernel/mm/transparent_hugepage/enabled) defrag $(cat /sys/kernel/mm/transparent_hugepage/defrag)"
  echo "numa_balancing $(cat /proc/sys/kernel/numa_balancing 2>/dev/null) perf_event_paranoid $(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null)"
  echo "clocksource $(cat /sys/devices/system/clocksource/clocksource0/current_clocksource 2>/dev/null)"
  echo "kconfig $(grep -E '^CONFIG_(HZ|PREEMPT_DYNAMIC|PREEMPT_VOLUNTARY|PREEMPT|PREEMPT_NONE|NO_HZ_IDLE|NO_HZ_FULL|INIT_ON_ALLOC_DEFAULT_ON|INIT_ON_FREE_DEFAULT_ON|PAGE_TABLE_ISOLATION|MITIGATION_[A-Z_]*|RETPOLINE|RETHUNK|CPU_SRSO|CALL_DEPTH_TRACKING|RANDOMIZE_KSTACK_OFFSET_DEFAULT|X86_KERNEL_IBT|HARDENED_USERCOPY|AUDITSYSCALL|MEMCG|NUMA_BALANCING|TRANSPARENT_HUGEPAGE_MADVISE|PER_VMA_LOCK|CONTEXT_TRACKING_USER|SECURITY_APPARMOR|SECCOMP)=' /boot/config-$(uname -r) 2>/dev/null | tr '\n' ' ')"
  echo "chosen cpus $CPUS node $NODE other_node ${OTHER:-none} membind [$MB]"
  cg=$(sed -n 's/^0:://p' /proc/self/cgroup 2>/dev/null)
  echo "clock $CLOCK uclamp_min $UCLAMP cgroup_uclamp_min $(cat /sys/fs/cgroup$cg/cpu.uclamp.min 2>/dev/null) cgroup_uclamp_max $(cat /sys/fs/cgroup$cg/cpu.uclamp.max 2>/dev/null) sched_util_clamp_min $(cat /proc/sys/kernel/sched_util_clamp_min 2>/dev/null)"
  echo "loadavg_before $(cat /proc/loadavg)"
  echo "jobs_on_node_begin"; squeue -w "$(hostname -s)" -o "%i %u %C %j %T" 2>/dev/null; echo "jobs_on_node_end"
  echo "binary $(md5sum < "$BIN" | cut -c1-32) $BIN"
} > "$O/machine.txt" 2>&1

T=${THREADS}
# helper threads beyond the CPUs chosen are skipped by the program itself
EXTRA=(--cpus "$CPUS" --threads "$T" --uclamp "$UCLAMP"); [ -n "$REPS" ] && EXTRA+=(--reps "$REPS")
for r in $(seq 1 "$RUNS"); do
  for g in $(echo "$GRPS" | tr , ' '); do
    f=$O/${g}_$r.log
    if [ "$g" = move ]; then
      [ -n "$OTHER" ] || { echo "CALIB skip move_b1 one_numa_node" > "$f"; continue; }
      echo "== $g run $r $(date +%T.%N) load $(cut -d' ' -f1-3 /proc/loadavg) cur_khz $(cat /sys/devices/system/cpu/cpu$C1/cpufreq/scaling_cur_freq 2>/dev/null)" > "$f"
      CALIB_MOVE_FROM=$NODE CALIB_MOVE_TO=$OTHER timeout 900 "$BIN" "${EXTRA[@]}" move >> "$f" 2>&1; echo "exit $?" >> "$f"
    else
      echo "== $g run $r $(date +%T.%N) load $(cut -d' ' -f1-3 /proc/loadavg) cur_khz $(cat /sys/devices/system/cpu/cpu$C1/cpufreq/scaling_cur_freq 2>/dev/null)" > "$f"
      timeout 900 $MB "$BIN" "${EXTRA[@]}" "$g" >> "$f" 2>&1; echo "exit $?" >> "$f"
    fi
    log "done $g run $r"
  done
done
{ echo "loadavg_after $(cat /proc/loadavg)"; echo "date_end $(date -Is)"; } >> "$O/machine.txt"
python3 -I "$HERE/calib_results.py" machine "$O/machine.txt" > "$O/machine.json" 2>> "$O/progress.txt"
log NATIVE_DONE
