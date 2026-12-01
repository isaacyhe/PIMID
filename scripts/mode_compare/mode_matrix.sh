#!/bin/bash
# mode_matrix.sh: run the SE-mode / OS-mode comparison on one machine, then print its tables.
#
#   scripts/mode_compare/mode_matrix.sh --out DIR [--tree TREE] [--host-tree TREE] [--jobs N]
#                                       [--set equiv|full|speed] [--kernels "stream_triad gemv ..."]
#                                       [--modes "se os"] [--starts "cold warm"] [--pes "1 8"] [--mems "ddr5 hbm3"]
#                                       [--forms "omp ser mpi"] [--mpi-ranks R] [--launch MODEL]
#
#   --tree       the PIMID tree whose build runs the cells (default: this tree)
#   --host-tree  the tree for the host cells (default: --tree)
#   --out        the run directory: one record per cell (mode_cell.py); a cell with a record is not run again
#   --jobs       cells at once (default 8)
#   --set        equiv (default): the equivalence matrix below; full / speed: the earlier sets (OpenMP only, 1/8/64
#                PEs, with the no-scratchpad and host-alone cells)
#   --modes      the modes to run (default "se os"; "os" reruns only the OS-mode side, e.g. after a profile refit)
#   --starts     the region's start states (simulation.roi_start, by --roi-start; default "cold warm")
#   --launch     the OS-mode cells' launch model (system.devices[].launch): driver (default), user_ring, resident,
#                or user_ring:interrupt (launch_config.completion: interrupt)
#
# The equiv set, every cell in SE mode and in OS mode, cold and warm:
#   <mem>_pe<N>_<se|os>_<form>_<kernel>_<start>   the device's PEs run the kernel's region; mem ddr5|hbm3, N 1|8;
#        form omp (OpenMP: SE benchmarks/pim_kernels/<k>/<k>_omp, OS the image's <k>_omp_pe), ser (serial: <k>, <k>_pe;
#        the region's thread continues on one PE), mpi (PIMID's MPI, one rank per PE: <k>_mpi, <k>_mpi_pe); kernel
#        null (OpenMP only: the region is one empty parallel region, the fixed cost of an offload) or a PIM kernel
#   hostmpi<R>_<se|os|osmpich>_<kernel>_<start>   MPI between R ranks on the host's cores (the 4-core baseline with
#        R + 1 cores, the device inert: PIMID_COSIM_NO_OFFLOAD=1): se and os PIMID's MPI (threads), osmpich MPICH
#        processes (os_config.mpi_runtime: mpich)
# OS-mode cells use deterministic snapshots, kept in OUT/snapshots; the first OS cell of each machine makes its
# snapshot (its record shows the boot), the others restore it.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
T="$(cd "$HERE/../.." && pwd)"; I=""; OUT=""; MAXJ=8; SET=equiv
KS="stream_triad gemv histogram stencil_2d bfs"; MODES="se os"; STARTS="cold warm"; PES="1 8"; MEMS="ddr5 hbm3"
FORMS="omp ser mpi"; MPIR=4; LAUNCH=driver
while [ $# -gt 0 ]; do
  case $1 in
    --tree) T="$(cd "$2" && pwd)"; shift 2;;
    --host-tree) I="$(cd "$2" && pwd)"; shift 2;;
    --out) OUT=$2; shift 2;;
    --jobs) MAXJ=$2; shift 2;;
    --set) SET=$2; shift 2;;
    --kernels) KS=$2; shift 2;;
    --modes) MODES=$2; shift 2;;
    --starts) STARTS=$2; shift 2;;
    --pes) PES=$2; shift 2;;
    --mems) MEMS=$2; shift 2;;
    --forms) FORMS=$2; shift 2;;
    --mpi-ranks) MPIR=$2; shift 2;;
    --launch) LAUNCH=$2; shift 2;;
    *) echo "mode_matrix.sh: unknown option $1" >&2; exit 2;;
  esac
done
[ -n "$OUT" ] || { echo "mode_matrix.sh: --out DIR is required" >&2; exit 2; }
[ -n "$I" ] || I=$T
mkdir -p "$OUT/cfg" "$OUT/bin" "$OUT/snapshots/co" "$OUT/snapshots/host"; OUT="$(cd "$OUT" && pwd)"
R=$OUT/cells; mkdir -p $R
python3 "$HERE/mode_configs.py" "$OUT/cfg" $([ -f "$I/examples/host_only_linux.yaml" ] && echo --host-tree "$I") \
    --mpi-ranks "$MPIR" --launch "$LAUNCH" >/dev/null

# the null program: SE-mode build (as benchmarks/pim_kernels), the OS-mode build (as the image's <kernel>_omp_pe),
# and a static build without the PE layer (host-alone OS cells)
HOOKS=$T/external/zsim/misc/hooks; LIBP=$T/guest/out/lib/libpimid.a
F=(-std=c++11 -O2 -Wall -I"$HOOKS")
PEWRAP=(@"$T/guest/out/lib/libpimid.wrap")
cp "$HERE/null_omp.c" "$OUT/bin/null_omp.cc"
g++ "${F[@]}" -fopenmp -Wl,-z,now -o "$OUT/bin/null_omp" "$OUT/bin/null_omp.cc" -lpthread
g++ "${F[@]}" -fopenmp -o "$OUT/bin/null_omp_st" "$OUT/bin/null_omp.cc" -static -Wl,-z,now -lpthread 2>/dev/null
g++ "${F[@]}" -DPIMID_FULL_SYSTEM -fopenmp -o "$OUT/bin/null_omp_pe" "$OUT/bin/null_omp.cc" "$LIBP" "${PEWRAP[@]}" \
    -static -Wl,-z,now -lpthread 2>/dev/null

declare -A KA=( [stream_triad]="--size 65536" [gemv]="--size 512" [histogram]="--size 65536 --bins 1024"
                [stencil_2d]="--size 128 --iters 10" [bfs]="--vertices 2048 --degree 8" )
# host cells: the kernels' default sizes (a host alone gives the kernels' placement step a one-unit geometry,
# which refuses the larger sizes)
declare -A KH=( [stream_triad]="--size 16384" [gemv]="--size 256" [histogram]="--size 16384 --bins 256"
                [stencil_2d]="--size 64 --iters 5" [bfs]="--vertices 512 --degree 8" )
throttle() { while [ "$(jobs -rp | wc -l)" -ge "$MAXJ" ]; do sleep 2; done; }
cell() {   # TAG TREE SNAPSHOTS POWER [mode_cell options] -- pimid arguments
  local tag=$1 tree=$2 cache=$3 pw=$4; shift 4
  [ -f "$R/$tag.json" ] && return
  throttle
  python3 "$HERE/mode_cell.py" --tree "$tree" --out "$R" --tag "$tag" --guest-cache "$cache" --timeout 9000 "$@" $pw \
      >> "$R/cells.txt" 2>&1 &
  sleep 0.5
}
want() { case " $MODES " in *" $1 "*) return 0;; esac; return 1; }   # MODE: is this mode in --modes

pe3() {   # MEM N MODE(se|os) FORM KERNEL START: one PE cell of the equiv set
  local mem=$1 n=$2 mode=$3 form=$4 k=$5 st=$6 wl ty cfgm
  want $mode || return 0
  if [ $mode = se ]; then cfgm=app; else cfgm=os; fi
  case $form in
    omp) ty=(--workload-type openmp)
         if [ $mode = se ]; then wl=$T/benchmarks/pim_kernels/$k/${k}_omp; else wl=$T/guest/out/bin/${k}_omp_pe; fi
         if [ $k = null ]; then if [ $mode = se ]; then wl=$OUT/bin/null_omp; else wl=$OUT/bin/null_omp_pe; fi; fi;;
    ser) ty=()
         if [ $mode = se ]; then wl=$T/benchmarks/pim_kernels/$k/$k; else wl=$T/guest/out/bin/${k}_pe; fi;;
    mpi) ty=(--workload-type mpi --mpi-ranks $n)
         if [ $mode = se ]; then wl=$T/benchmarks/pim_kernels/$k/${k}_mpi; else wl=$T/guest/out/bin/${k}_mpi_pe; fi;;
  esac
  cell "${mem}_pe${n}_${mode}_${form}_${k}_${st}" "$T" "$OUT/snapshots/co" --power -- --method exec \
      --config "$OUT/cfg/${mem}_pe${n}_${cfgm}.yaml" --workload "$wl" ${KA[$k]:-} "${ty[@]}" --roi-start $st
}
hmpi() {   # MODE(se|os|osmpich) KERNEL START: MPI between host ranks
  local mode=$1 k=$2 st=$3 wl
  case $mode in se) want se || return 0;; *) want os || return 0;; esac
  case $mode in
    se) wl=$I/benchmarks/pim_kernels/$k/${k}_mpi;;
    os) wl=$I/guest/out/bin/${k}_mpi;;
    osmpich) wl=$I/guest/out/bin/${k}_mpich;;
  esac
  cell "hostmpi${MPIR}_${mode}_${k}_${st}" "$I" "$OUT/snapshots/host" --power --env PIMID_COSIM_NO_OFFLOAD=1 -- --method exec \
      --config "$OUT/cfg/hostmpi${MPIR}_${mode}.yaml" --workload "$wl" ${KH[$k]:-} --workload-type mpi --mpi-ranks $MPIR \
      --roi-start $st
}

if [ "$SET" = equiv ]; then
  # 1. the snapshots: one OS-mode cell per machine first (it makes the snapshot)
  for n in $PES; do pe3 ddr5 ${n} os omp null cold; done
  case " $STARTS " in *" cold "*) st0=cold;; *) st0=${STARTS%% *};; esac
  hmpi os stream_triad $st0; hmpi osmpich stream_triad $st0
  wait
  # 2. the long cells first: OS mode, 8 PEs, MPI and stencil
  for st in $STARTS; do
    for n in $(echo $PES | tr " " "\n" | sort -rn); do
      for mem in $MEMS; do
        for form in $FORMS; do
          for k in $KS; do pe3 $mem $n os $form $k $st; done
          [ $form = omp ] && pe3 $mem $n os omp null $st
        done
      done
    done
    for k in $KS; do hmpi osmpich $k $st; hmpi os $k $st; done
  done
  for st in $STARTS; do
    for n in $PES; do
      for mem in $MEMS; do
        for form in $FORMS; do
          for k in $KS; do pe3 $mem $n se $form $k $st; done
          [ $form = omp ] && pe3 $mem $n se omp null $st
        done
      done
    done
    for k in $KS; do hmpi se $k $st; done
  done
  wait
  python3 "$HERE/mode_table.py" --csv "$OUT/cells.csv" --equivalence "$R" > "$OUT/tables.md"
  echo "mode_matrix.sh: $(ls "$R"/*.json | wc -l) cells; tables in $OUT/tables.md, every value in $OUT/cells.csv"
  exit 0
fi

co() {   # MEM N MODE KERNEL POWER (the full and speed sets: OpenMP, app = SE mode)
  local mem=$1 n=$2 mode=$3 k=$4 pw=$5 wl cfgmode=$3
  case $mode in
    os)        wl=$T/guest/out/bin/${k}_omp_pe;;
    appstatic) wl=$T/guest/out/bin/${k}_omp; cfgmode=app;;
    *)         wl=$T/benchmarks/pim_kernels/$k/${k}_omp;;
  esac
  [ "$k" = null ] && case $mode in os) wl=$OUT/bin/null_omp_pe;; *) wl=$OUT/bin/null_omp;; esac
  local tag=${mem}_pe${n}_${mode}_${k}; [ "$pw" = --no-power ] && tag=${tag}_np
  cell "$tag" "$T" "$OUT/snapshots/co" "$pw" -- --method exec --config "$OUT/cfg/${mem}_pe${n}_${cfgmode}.yaml" \
      --workload "$wl" ${KA[$k]:-} --workload-type openmp
}
ho() {   # KIND KERNEL
  local kind=$1 k=$2 wl env=()
  case $kind in
    host4_app) wl=$I/benchmarks/pim_kernels/$k/${k}_omp; env=(--env PIMID_COSIM_NO_OFFLOAD=1);;
    host4_os)  wl=$I/guest/out/bin/${k}_omp; env=(--env PIMID_COSIM_NO_OFFLOAD=1);;
    *)         wl=$I/guest/out/bin/${k}_omp;;
  esac
  if [ "$k" = null ]; then case $kind in host4_app) wl=$OUT/bin/null_omp;; *) wl=$OUT/bin/null_omp_st;; esac; fi
  [ -f "$OUT/cfg/$kind.yaml" ] || return
  cell "${kind}_${k}" "$I" "$OUT/snapshots/host" --power "${env[@]}" -- --method exec --config "$OUT/cfg/$kind.yaml" \
      --workload "$wl" ${KH[$k]:-} --workload-type openmp
}

# 1. one OS-mode cell per machine first: it makes the machine's snapshot
for n in 64 8 1; do co ddr5 $n os null --power; done
if [ "$SET" = full ]; then ho host4_os null; ho hostalone_os null; fi
wait
if [ "$SET" = speed ]; then
  for n in 1 8 64; do
    for k in null stream_triad gemv; do co ddr5 $n app $k --power; co ddr5 $n os $k --power; done
  done
  ho host4_app stream_triad; ho hostalone_os stream_triad; ho host4_app null
else
  for n in 64 8 1; do
    for mem in ddr5 hbm3; do
      for k in $KS; do co $mem $n os $k --power; done
      [ $mem = hbm3 ] && co $mem $n os null --power
    done
  done
  for k in $KS null; do ho host4_os $k; ho hostalone_os $k; ho host4_app $k; done
  for n in 1 8 64; do co ddr5 $n os stream_triad --no-power; co ddr5 $n app stream_triad --no-power; done
  for n in 64 8 1; do
    for mem in ddr5 hbm3; do
      for k in $KS null; do co $mem $n app $k --power; co $mem $n appnospm $k --power; done
    done
    co ddr5 $n appstatic stream_triad --power
  done
fi
wait
python3 "$HERE/mode_table.py" --csv "$OUT/cells.csv" "$R" > "$OUT/tables.md"
echo "mode_matrix.sh: $(ls "$R"/*.json | wc -l) cells; tables in $OUT/tables.md, every value in $OUT/cells.csv"
