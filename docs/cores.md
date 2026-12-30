# PE Core Models

Four core models are available for PIM device PEs (`pim.pe.type`) and, in a
co-simulation, for hosts (`system.hosts[].core_type`) and devices (`system.devices[].pe_type`).
In a co-simulation every model's device elements count their cycles on the device's clock ((1.12.288); see
[cosim.md](cosim.md)).
The in-order model also runs as the scalar single-issue PE (`issue_width: 1`,
`branch_predictor: none`; see below), which replaced `simple_core` in 1.12.1.

| Value | ZSim engine | What it models |
|---|---|---|
| `compute_unit` | ALU | A datapath, not a processor: a register file, arithmetic units, a result bus and a resident instruction store, with no caches and no speculation. Sized by `pim.pe.lanes` / `operand_width` / `floating_point` / `imem_bytes` and shaped by the scaling factors below. The default device element. Alias: `alu_core`, kept permanently (most configurations, the examples included, name it). |
| `in_order_core` | InOrder | Decode-driven in-order pipeline: real RAW-dependency stalls, functional-unit latencies, and issue in program order (no reordering; `pim.pe.issue_width`, default 2), plus the cross-PE memory-contention weave (`CoreRecorder`). Branch prediction per `pim.pe.branch_predictor`: `pag` (default, from the core record) or `none`. Aliases: `InOrder`, `in-order`, `in_order`. |
| `ooo_core` | Out-of-order | Out-of-order superscalar, 4-issue. A processing element's window is Westmere-class (128-entry ROB); a host core's window is the core record's `ooo_host` (Golden Cove: 512-entry ROB, see below). Aliases: `OOO`, `OoO`, `ooo`, `out-of-order`. |
| `null_core` | Null | No timing model: counts instructions (cycles == instrs, IPC = 1) and drops all memory accesses (empty load/store handlers, so no NoC traffic). An IPC = 1 control/upper-bound baseline. Aliases: `Null`, `null`. |

Any other value is rejected with an error listing the valid names.

**Retired: `simple_core` (1.12.1).** `simple_core` and its aliases
`Simple` / `simple` are refused, with a message naming the replacement:
`in_order_core` with `pim.pe.issue_width: 1` and `pim.pe.branch_predictor: none`
(for a device node: `system.devices[].pe_type: in_order_core` with
`system.devices[].pim.pe.issue_width: 1` and `system.devices[].pim.pe.branch_predictor: none`;
for a host: `system.hosts[].core_type: in_order_core` with `system.hosts[].issue_width: 1` and
`system.hosts[].branch_predictor: none`).
Its IPC = 1 bound modelled no real PE class -- on the 1.11.x corpus it sat
between 0.77x and 1.13x of `in_order_core` in cycles depending on the kernel,
a bound rather than an element. For an IPC = 1 control bound without memory
traffic, `null_core` remains.

## What every model shares, and what none of them are

All four consume the same host instruction stream: the emulator executes the real
guest binary and reports retired instruction counts and load/store addresses.
The instruction set is the guest's (`pim.pe.isa`, below): one ISA for the run,
decoded into the same internal uop and instruction-class stream for every core
model.

The compute unit does not decode at all. It charges every instruction the same
scaled cost, so it does not distinguish a
floating-point operation from an integer one. What it does model -- and what its
knobs describe -- is the cost of an operation and the cost of reaching data: the
memory-interface path, locality, and the in-memory network. Use it for
memory-bound kernels, which is what it is for. (1.14.20) `pim.pe.compute_unit.model: class`
is the other cost: it prices each instruction by its class and operand vector width, so
the unit's width changes timing ([Class-aware cost](#class-aware-cost-pimpecompute_unit-11421)).
(1.14.21) `pim.pe.translation` adds the other thing a processor has and the compute unit does not: address translation
([Address translation](#address-translation-pimpetranslation-11423)).

That boundary is deliberate and worth stating in any write-up: the memory side of
an element is modelled in detail, the compute side crudely. Processing in memory
exists for memory-bound work, so the well-modelled half is the half that
dominates -- but results about compute-bound kernels on these elements do not
follow from this simulator.

## PE instruction set (`pim.pe.isa`)

A run has one instruction set. `pim.pe.isa` selects it; the default is
`x86_64`, and the environment variable `PIMID_PE_ISA` overrides the YAML value
(same key, as `PIMID_INORDER_WIDTH` overrides `pim.pe.issue_width`).

| Value | Status | Guest emulator | Guest libraries | Guest MPI shim |
|---|---|---|---|---|
| `x86_64` | default | `qemu-x86_64` | `guest-sysroot/noble` | `guest-shim/libpimid_mpi.so` |
| `rv64` | available (1.14.14) | `qemu-riscv64` | `guest-sysroot/noble-riscv64` | `guest-shim/rv64/libpimid_mpi.so` |
| `aarch64` | available (1.14.15) | `qemu-aarch64` | `guest-sysroot/noble-arm64` | `guest-shim/aarch64/libpimid_mpi.so` |

**SE mode only.** In SE mode the workload is one guest process under QEMU
user mode, so its host threads and its PE threads are the same threads and
share the ISA: the host cores and the PE elements consume the same decoded
instruction stream. A guest kernel (`os: linux`, [modes.md](modes.md)) and any
co-simulation that boots one run x86-64; a non-x86 `pim.pe.isa` there is
refused with a FATAL line naming the key.

RV64 means RV64GC: I, M, A, F, D, C (compressed forms are expanded), Zicsr and
Zifencei. The decoder (`external/zsim/src/riscv_decoder.h`) emits the same
DynUop form as the x86-64 one (`x86_decoder.h`), with `x1`..`x31` and
`f0`..`f31` on scoreboard indices 1..31 and 96..127; `x0` is never a
dependency. (1.14.16) Each core model applies its own micro-op profile
(`params/isa/rv64.yaml`): the in-order core the SpacemiT X60 table, the
out-of-order core the SiFive P550 table; see
[Per-ISA micro-op profiles](#per-isa-micro-op-profiles). An FMA's micro-op,
x86-64 or RISC-V, depends on all three source operands; an atomic is a load
and a store, a fence is a serializing uop. The instruction-class census the power model reads is filled
the same way (int ALU/multiply/divide by operand width, FP operations by
precision, vector moves by form). An encoding the decoder does not know is
counted, printed once per opcode when the run ends (`[pe] decoder: ...`) and
executed as one generic ALU uop -- never fatal, the same policy as the x86
decoder.

AArch64 means the A64 base instruction set (ARMv8-A, the compiler's default
`-march`). The decoder (`external/zsim/src/aarch64_decoder.h`, 1.14.15)
emits the same DynUop form; (1.14.16) each core model applies its own
micro-op profile (`params/isa/aarch64.yaml`, the Arm Cortex-A520 in-order
table and the Cortex-X925 out-of-order table; see
[Per-ISA micro-op profiles](#per-isa-micro-op-profiles)), with `x0`..`x30`
on scoreboard indices 1..31, `sp` 32, NZCV one flags register 33 and
`v0`..`v31` 96..127. Loads and stores follow QEMU's per-instruction plugin
callbacks one for one (1.14.15): an integer `LDP`/`STP` is one memory
operation (8 bytes for a W pair or `LDPSW`, 16 for an X pair), a SIMD&FP
pair is two operations, an `LD1`/`ST1` multiple structure is one 8-byte beat
per register (two for Q), `LD2`..`LD4` are one operation per element and
structure register, a single-lane `LD1`..`LD4`/`LD1R`.. is one per structure
register, and an `STXR`/`STXP` is the monitor's load plus the conditional
store. Pre/post-index writeback writes the base register with its own uop,
and every destination of a pair (including the base under writeback) is
written by some micro-op. Exclusives and the LSE atomics are a load and a
store, and the acquire/release forms a fence. Scalar floating point and the
Advanced SIMD forms cover the vectorised
kernels: packed `FADD`/`FSUB`/`FMUL`/`FDIV` and `FMLA`/`FMLS` are counted
with their lane count, and FMA-like instructions read three sources (`Rn`,
`Rm`, `Ra`; `FMLA`/`FMLS` also read their destination). The AArch64 GCC
contracts `a*b+c` into `FMADD`/`FMLA` at `-O2`, as the RISC-V GCC contracts it
into the FMA forms, so the two ISAs report the fused operations the same way.
DMB/DSB/ISB are fences; YIELD and every HINT are NOPs. (1.14.15) The run pins
QEMU's guest CPU to `cortex-a53`, an ARMv8.0-A implementation. QEMU's
linux-user default is `-cpu any`, which `arm_cpu_class_by_name()`
(`target/arm/cpu.c`) maps to `max` (`linux-user/aarch64/elfload.c` returns
`any`); `max` advertises SVE, LSE, MOPS and the later extensions. glibc
2.39's IFUNC list (`__libc_ifunc_impl_list`) has the variants
`__memcpy_sve`, `__memmove_sve`, `__memcpy_mops`, `__memset_mops` and
`__memcpy_a64fx`, and on `max` it selects one of those for `memcpy`/`memmove`/
`memset`; SVE is outside the modelled ARMv8.0-A element and the decoder, and
a MOPS `cpymem`/`setmem` runs in a QEMU helper where the plugin sees no
per-access callback. `cortex-a53` clears HWCAP_SVE, HWCAP_ATOMICS (LSE) and
HWCAP_MOPS, so the guest selects the Advanced SIMD/generic routines
(`__memcpy_generic`, `__memcpy_thunderx2`, `__strlen_asimd`,
`__memset_zva64`) and its atomics stay the `ldaxr`/`stxr` sequences compiled
for `-march=armv8-a`. The x86-64 and rv64 runs pass no `-cpu`: their
linux-user defaults (`linux-user/x86_64/elfload.c` and
`linux-user/riscv/elfload.c`) return `max`, so those guests see QEMU's `max`
CPU model. An encoding outside the decoder's scope (SVE) is still counted and
listed, never fatal.

The rv64 workload binary is cross-built by `scripts/build_guest_isa.sh` with
Ubuntu 24.04's riscv64 cross g++ 13.3.0 (the x86 build's compiler version),
against the same pinned noble packages (glibc 2.39, GCC 14.2 runtime); see
[build.md](build.md#cross-built-pe-isa-guests). `examples/pe_isa_rv64.yaml`
is a small device-scope `gemv_omp` cell that uses the files the script
installs. The run prints one
`[pe] isa: rv64 ...` line naming the emulator, the guest sysroot and the
guest MPI shim; an x86-64 run prints nothing new.

(1.14.15) The aarch64 guest is built the same way with Ubuntu 24.04's aarch64
cross g++ 13.3.0 against the same package versions
(`scripts/build_guest_isa.sh aarch64`); `examples/pe_isa_aarch64.yaml` is the
same `gemv_omp` cell for that ISA, and the run prints one
`[pe] isa: aarch64 ...` line. Both cross targets use the same source-level
flags as the native x86-64 kernels (`-O2`, the default `-march`).

## Per-ISA micro-op profiles

(1.14.16) A decoder assigns each instruction a profile class and tags its
micro-op with the class; the core model that executes the micro-op replaces
the micro-op's latency, port mask and occupancy with the entry of its own
profile. The in-order and the out-of-order core share one decoded block, so
they carry separate tables: `params/isa/rv64.yaml`,
`params/isa/aarch64.yaml` and `params/isa/x86_64.yaml` hold an `in_order`
and an `ooo` table (1.14.17: the x86-64 tables are Golden Cove for
out-of-order and Skymont for in-order). A run replaces the file or single
entries with `pim.pe.isa_profile`
([yaml_reference.md](yaml_reference.md#pimpeisa_profile)). A class a profile
does not list takes its `GENERIC` entry. The port mask is 32 bits: the
X925's 23 issue pipelines (p0..p22), Golden Cove's 12 (p0..p11) and
Skymont's 31 (p0..p30). (1.14.17) A model map may also state
`micro_fusion` and `macro_fusion`; a core applies the decoder's fusion marks
only when its own profile states the rule. A `MAC` class separates an
integer multiply-accumulate with an
addend (`MADD`, `MSUB`, `SMADDL`, `UMADDL`) from a plain multiply
(`IMUL`): the two guides document a faster accumulate path for the former,
and a `MUL` result feeding a `MAC` must not take it. The tables' `acc` column is the accumulate-forwarding latency of the FMA and MAC classes: the accumulator (third source) is forwarded
that many cycles after the producer issues, while the full result takes the
class latency. The early path opens only when the accumulator register's
last producer is itself a class with `acc > 0`: an FMA whose addend comes
from a load or an FADD waits for the full producer latency.

The reference cores are public cores of each ISA. A profile gives a
reference core's instruction timings only -- latency, execution pipelines,
occupancy, micro-op rules and accumulator forwarding. It does not set core
size: issue width, ROB and queue sizes, fetch width, the branch predictor and
the caches are the run's configuration on every ISA, so a PE with a profile
is not a model of the reference core. The AArch64 out-of-order timings are
the Cortex-X925 guide's, the AArch64 in-order timings the Cortex-A520
guide's, the rv64 timings those of the P550 and X60 sources and published
measurements named below, and the x86-64 timings Golden Cove's
(out-of-order) and Skymont's (in-order). Dependent-chain and throughput
microbenchmarks run under the simulator reproduce each entry; they check
per-instruction timings, not whole-kernel run time against a chip.

- RV64 in-order: SpacemiT X60 (the core in the SpacemiT K1). SpacemiT's X60
  core page gives an 8-stage, in-order dual-issue pipeline. The instruction
  values are the upstream LLVM model
  `llvm/lib/Target/RISCV/RISCVSchedSpacemitX60.td` at commit
  `3516ad05dfd674d731487cb67bbfe48f7e1fda9c`, whose header states it is
  "based on documentation of the C908 and experiments on real hardware
  (bpi-f3)". PR #144730 measured the load, store and atomic values on a
  BPI-F3 board; the arithmetic and FP values come from the C908
  documentation as modelled in that file and were checked with
  llvm-exegesis (PR #137343). The X60 is reported to share the C908's
  pipeline; that is a report, not a verified fact.
- RV64 out-of-order: SiFive P550 (the core in the ESWIN EIC7700X). SiFive's
  P550 product page and P550 8MC data sheet give a thirteen-stage,
  triple-issue out-of-order pipeline. Chips and Cheese, "Inside SiFive's
  P550 Microarchitecture" (26 January 2025), measured FP add, multiply and
  FMA at 4 cycles on two FP pipes, a 32 KB L1D at 3 cycles, and one load
  plus one store AGU. The integer, divide and FP-divide timings and the
  seven-pipeline layout are the upstream LLVM model that `sifive-p550` uses,
  `llvm/lib/Target/RISCV/RISCVSchedSiFiveP500.td` at commit
  `b76d08a8fc46684c43728eb3c097718d0b6c00b7` and its base
  `RISCVSchedSiFive8.td`; the PR that added the P550 model (#124639)
  attributes only the ROB size to the Chips and Cheese measurement. The
  P550 Core Complex Manual page on sifive.com
  (`document-file/p550-8mc-core-complex-manual-21g3`) returns 404, so no
  value below is taken from that manual.
- AArch64 in-order: Arm Cortex-A520 r0p1, *Arm Cortex-A520 Core Software
  Optimization Guide*, PJDOC-1505342170-671342, Issue 1.2, 29 May 2023:
  Section 2.1 (pipeline, printed p. 10-11), Sections 3.2-3.8 (branch, ALU,
  multiply/divide, loads, stores; p. 12-21), Sections 3.12-3.15 (FP scalar,
  p. 24-28), Section 4.1 (issue constraints, p. 72), Section 4.7 (SIMD MAC
  forwarding, p. 74) and Section 4.11 (cache access latencies, p. 77).
- AArch64 out-of-order: Arm Cortex-X925, *Arm Cortex-X925 Core Software
  Optimization Guide*, 109842, Issue 5.0, 22 May 2025 (r0p2): Section 2.1
  and Figure 2-1 (23 issue pipelines, p. 11-12),
  Table 2-1 (p. 13), Table 3-1 (pipeline symbols, p. 14), Tables 3-2 to 3-8
  (branch, ALU, multiply/divide, loads, stores; p. 15-20), Tables 3-11 to
  3-14 (FP, p. 21-24), Sections 3.16-3.17 (ASIMD, p. 25-31), Section 4.1
  (dispatch constraints, p. 54), Section 4.6 (forwarding regions, p. 56-57)
  and Section 4.11 (zero-latency MOVs, p. 60-61). (1.14.17) Checked on a
  Cortex-X925 r0p1 in a GB10 system (one core, user-mode cycle counter):
  integer add 1.0, integer multiply 2.0, FP add 2.0, FP multiply 3.0, FMA
  4.0 with an accumulator chain at 2.0, and L1 load-to-use 4.0 cycles, the
  guide's values. An FMA whose addend comes from an FP add measured 5.0, one
  cycle under the two latencies' sum: the core passes an FP add's result to
  an FMA's accumulator early, which the profile does not (it grants the
  accumulate latency only from a multiply-accumulate). (1.14.18) Divide and
  square root on the same core: FDIV.S 8, FDIV.D 13, FSQRT.S 9 and FSQRT.D
  14 cycles, integer divide 20 with a 62-bit quotient, FP divide one per
  cycle; the profile carries the measured FDIV.D, FSQRT.S and FSQRT.D (the
  guide's values were 12, 8 and 12).
- x86-64 out-of-order: Intel Golden Cove, the P-core of Sapphire Rapids.
  The ports are the *Intel 64 and IA-32 Architectures Optimization Reference
  Manual*, order 248966-051 (Volume 1), Section 2.4.1 "Golden Cove
  Microarchitecture Overview", Figure 2-2 and Table 2-3 (printed
  p. 2-11..2-13). The instruction values are Intel, "Instruction Throughput
  and Latency", Ref# 354207-001US, January 2023 (processors based on Golden
  Cove, server), checked against Intel, "Intel Processors and Processor
  Cores based on Golden Cove Microarchitecture: Instruction Throughput and
  Latency", 350392-002US, revision 2.0, March 2022 (client), and against
  uops.info's measured Alder Lake-P tables (a published measurement). A
  1.14.17 microbenchmark run on a Sapphire Rapids system measured every
  row the kernels use; the values below are the documents' because no
  measured value differed by 1 cycle or more in latency or 10 % or more in
  throughput.
- x86-64 in-order: Intel Skymont, the E-core of the Core Ultra 200V series
  and of Xeon 6 E-core parts. The instruction values are Intel, "Intel
  Processors and Processor Cores based on Skymont Microarchitecture:
  Instruction Throughput and Latency",
  https://www.intel.com/content/www/us/en/content-details/837381/, workbook
  `Xeon-6-e-core-Latency-Throughput.xlsx`, sheets "Skymont Microarch.
  Compute" and "Skymont Microarch. Branch" (the page states no revision;
  the workbook was last modified 2024-10-28). The workbook does not name
  execution ports; the port layout is from Chips and Cheese, "Skymont:
  Intel's E-Cores reach for the Sky", 3 October 2024 (four integer
  schedulers with two ports each, integer multipliers and shifters not
  scaled up, a quad-pipe FPU, three load and four store AGUs, two stores
  per cycle). Skymont is itself an out-of-order core; only its instruction
  timings are used, because no current x86 core is in-order. The model
  executes them on PIMID's in-order core, so an x86-64 in-order run is not
  a simulation of Skymont's out-of-order pipeline.

Five classes were added because the documents distinguish the instruction
form from the class that used to carry it: `SHIFT` (integer shift/rotate;
two ports on Golden Cove, four on Skymont), `VECSHIFT` (vector shift),
`VECMUL` (packed-integer multiply), `XGMOV` (`movd`/`movq` between a GPR
and an XMM register) and `CMOV` (conditional move). The table entries they
replace, and what the old class could not say, are in the x86-64 section
below.

### x86-64: Golden Cove (out-of-order) and Skymont (in-order)

Ports. Golden Cove's twelve ports are the optimization manual's Table 2-3
and Figure 2-2: p0/p1/p5/p6/p11 integer ALU and LEA, p0/p6 integer shift and
the two branch ports (Jump1/Jump2), p1 integer multiply and divide, p0/p1
FMA and FP multiply, p1/p5 the fast FP adders, p0 FP divide, p0/p1/p5
vector ALU, p0/p1 vector shift, p2/p3/p10 load, p7/p8 store address and
p4/p9 store data. Skymont's workbook names no ports; the layout is Chips
and Cheese's: p0..p7 integer ALU, p8..p11 shift, p12/p13 integer multiply
(p12 also divide), p14/p15 branch, p16..p19 FP add/FMA/vector ALU/multiply/
shift, p16/p17 FP multiply/convert/compare/GPR<->XMM move, p16/p17/p18
vector move, p22 and p30 FP divide, p23..p25 load, p26..p29 store address.
The store row's occupancy 1 gives the documented two stores per cycle
through four address ports.

The abbreviations in the source column: **M** = *Intel 64 and IA-32
Architectures Optimization Reference Manual*, order 248966-051, Section
2.4.1, Figure 2-2 and Table 2-3 (p. 2-11..2-13); **D** = Intel,
"Instruction Throughput and Latency", Ref# 354207-001US, January 2023
(Golden Cove server), CSV; **C** = Intel, "Intel Processors and Processor
Cores based on Golden Cove Microarchitecture: Instruction Throughput and
Latency", 350392-002US, revision 2.0, March 2022 (client), CSV;
**U** = uops.info's measured Alder Lake-P tables, downloaded 2026-12-09;
**X** = the 1.14.17 microbenchmark on a Sapphire Rapids system; **S** =
the Skymont workbook, 837381, sheets "Skymont Microarch. Compute" and
"Skymont Microarch. Branch"; **CC** = Chips and Cheese, "Skymont: Intel's
E-Cores reach for the Sky", 3 October 2024. Measured (X), cycles per
instruction: FP add 2.0, FP multiply 4.0, FMA 4.0 (accumulator and
multiplicand, single and double), FP divide 14.0 with one per 4 cycles,
integer multiply 3.0 with one per cycle, integer divide 15 with one per 10
cycles (the document gives 14-18 by operand); every one within a cycle of
the documents, so no value needed a measured override. A dependent chain of
`add $1` measured 0.25 cycles per instruction, below the documents' 1-cycle
latency; the ALU row keeps 1.

**Golden Cove (out-of-order)**

| class | latency | ports | occupancy | source |
|---|---|---|---|---|
| ALU | 1 | p0,p1,p5,p6,p11 | 0 | M (5 ALUs); D ADD lat 1, TP 0.2; U p0156B |
| MOV | 0 | p0,p1,p5,p6,p11 | 0 | D MOV r,r lat 0, TP 0.1667 (move elimination); U |
| LEA | 1 | p0,p1,p5,p6,p11 | 0 | M (LEA on the ALUs); D lat 1, TP 0.2 |
| SHIFT | 1 | p0,p6 | 0 | M (Shift on p0/p6); D SHL TP 0.5; U p06 |
| CMOV | 1 | p0,p6 | 0 | D CMOVZ lat 1, TP 0.5; U p06 |
| IMUL | 3 | p1 | 0 | M (Int Mul on p1); D IMUL r64 lat 3, TP 1; U |
| IDIV | 18 | p1 | 9 | M (Int Div on p1); D TP 10; U quotient 14, remainder 18 |
| FADD | 2 | p1,p5 | 0 | M (Fast Adder on p1/p5); D ADDSS/SD lat 2, TP 0.5; U p15 |
| FMUL | 4 | p0,p1 | 0 | M (FMA units); D MULSD lat 4, TP 0.5; U p01 |
| FDIV | 14 | p0 | 3 | M (FP Div on p0); D DIVSD lat 14, TP 4; U p0 |
| FMA | 4 | p0,p1 | 0 | M; D VFMADD231SD lat 4, TP 0.5; U |
| VECMOV | 1 | p0,p1,p5 | 0 | M (Vec ALU); D MOVSD reg lat 1, TP 0.333; U p015 |
| VECALU | 1 | p0,p1,p5 | 0 | M (Vec ALU 3x256); D PADDB lat 1, TP 0.333; U p015 |
| VECSHIFT | 1 | p0,p1 | 0 | M (Vec Shift 2x256); D PSLLD imm lat 1, TP 0.5; U p01 |
| VECMUL | 5 | p0,p1 | 0 | D PMULLW lat 5, TP 0.5; U p01 |
| XGMOV | 3 | p0,p5 | 1 | U MOVQ lat 3, TP 1 (p0/p5); D MOVQ lat 3 (GPR<-XMM) |
| BRANCH | 1 | p0,p6 | 0 | M (Jump1/Jump2); U JZ TP 0.5, p06 |
| NOP | 1 | p0,p1,p5,p6,p11 | 0 | M (the ALUs) |
| FENCE | 1 | p0,p1,p5,p6,p11 | 0 | M (the ALUs) |
| GENERIC | 1 | p0,p1,p5,p6,p11 | 0 | M (the ALUs) |
| FADDS | 2 | p1,p5 | 0 | D ADDSS lat 2, TP 0.5; U |
| FADDD | 2 | p1,p5 | 0 | D ADDSD lat 2, TP 0.5; U |
| FMULS | 4 | p0,p1 | 0 | D MULSS lat 4, TP 0.5; U |
| FMULD | 4 | p0,p1 | 0 | D MULSD lat 4, TP 0.5; U |
| FMAS | 4 | p0,p1 | 0 | D VFMADD231SS lat 4, TP 0.5; U |
| FMAD | 4 | p0,p1 | 0 | D VFMADD231SD lat 4, TP 0.5; U |
| FDIVS | 11 | p0 | 2 | D DIVSS lat 11, TP 3 |
| FDIVD | 14 | p0 | 3 | D DIVSD lat 14, TP 4 |
| FSQRTS | 12 | p0 | 2 | D SQRTSS lat 12, TP 3 |
| FSQRTSD | 18 | p0 | 5 | D SQRTSD lat 18, TP 6 |
| CONVERT | 7 | p0 | 0 | D CVTSI2SD 5 / CVTSD2SI 7, TP 1; U two uops |
| FCMP | 3 | p0 | 0 | D COMISD lat 3, TP 1; U p0 |
| LOAD | 1 | p2,p3,p10 | 0 | M (three load ports); load-to-use is the cache model's |
| STORE | 1 | p7,p8 | 0 | M (store address p7/p8) |
| STORE_DATA | 1 | p4,p9 | 0 | M (store data p4/p9) |

**Skymont (in-order)**

| class | latency | ports | occupancy | source |
|---|---|---|---|---|
| ALU | 1 | p0..p7 | 0 | S ADD/AND/CMP/OR/SUB/XOR/TEST lat 1, TP 0.125; CC eight ALU ports |
| MOV | 1 | p0..p7 | 0 | not stated by S; the ALU row and CC |
| LEA | 1 | p0..p7 | 0 | not stated by S; the ALU row and CC |
| SHIFT | 1 | p8..p11 | 0 | S ROL/SHL imm lat 1, TP 0.25; CC shifters not scaled up (four) |
| CMOV | 2 | p0..p3 | 0 | S CMOVxx lat 2, TP 0.25 |
| IMUL | 5 | p12,p13 | 0 | S IMUL r64 lat 5, TP 0.5 |
| IDIV | 41 | p12 | 19 | S IDIV r64 9-41, TP 4.5-20.5; upper bounds |
| FADD | 2 | p16..p19 | 0 | S ADDPS/ADDSD/ADDSS lat 2, TP 0.25; CC quad-pipe FPU |
| FMUL | 3 | p16,p17 | 0 | S MULPS/MULSD/MULSS lat 3, TP 0.5 |
| FDIV | 13 | p22 | 3 | S DIVSD lat 13, TP 4 |
| FMA | 4 | p16..p19 | 0 | S VF(N)MADD/SUB lat 4, TP 0.25 |
| VECMOV | 1 | p16,p17,p18 | 0 | S MOVSD/MOVSS reg lat 1, TP 0.33 |
| VECALU | 1 | p16..p19 | 0 | S PADDB lat 1, TP 0.25 |
| VECSHIFT | 1 | p16..p19 | 0 | S PSLLD lat 1, TP 0.25 |
| VECMUL | 3 | p16..p19 | 0 | S PMULLW/PMULHW 3, TP 0.25 (PMULLD 4, TP 0.5) |
| XGMOV | 5 | p16,p17 | 0 | S MOVQ r64,xmm 5 / xmm,r64 4, TP 0.5 |
| BRANCH | 1 | p14,p15 | 0 | S Jcc lat 1, TP 0.5; CC reports a third not-taken branch port |
| NOP | 1 | p0..p7 | 0 | the ALU row |
| FENCE | 1 | p0..p7 | 0 | the ALU row |
| GENERIC | 1 | p0..p7 | 0 | the ALU row |
| FADDS | 2 | p16..p19 | 0 | S ADDSS lat 2, TP 0.25 |
| FADDD | 2 | p16..p19 | 0 | S ADDSD lat 2, TP 0.25 |
| FMULS | 3 | p16,p17 | 0 | S MULSS lat 3, TP 0.5 |
| FMULD | 3 | p16,p17 | 0 | S MULSD lat 3, TP 0.5 |
| FMAS | 4 | p16..p19 | 0 | S VF(N)MADD/SUB lat 4, TP 0.25 |
| FMAD | 4 | p16..p19 | 0 | S VF(N)MADD/SUB lat 4, TP 0.25 |
| FDIVS | 10 | p22,p30 | 4 | S DIVSS lat 10, TP 2.5 (two divide pipes x occupancy 4) |
| FDIVD | 13 | p22 | 3 | S DIVSD lat 13, TP 4 |
| FSQRTS | 11 | p22 | 2 | S SQRTSS lat 11, TP 3 |
| FSQRTSD | 17 | p22 | 5 | S SQRTSD lat 17, TP 6 |
| CONVERT | 7 | p16,p17 | 0 | S CVTSI2SD/SS 7, CVTSD2SI/SS2SI 5, TP 0.5 |
| FCMP | 5 | p16,p17 | 0 | S (U)COMISD/(U)COMISS lat 5, TP 0.5 |
| LOAD | 1 | p23,p24,p25 | 0 | CC three load AGUs; S does not list loads |
| STORE | 1 | p26..p29 | 1 | CC four store AGUs, two stores per cycle |

**Micro-op rules**

| rule | source | before | after |
|---|---|---|---|
| micro-fusion: a load+op instruction is one micro-op through decode/rename/retire and two in the scheduler | M Section 3.4.2.1 (p. 3-11..3-12) | the decoder emitted a load uop and an ALU/FP uop; both counted against the core's issue width and retired separately | the execution half is marked FUSE_MICRO; a core whose profile states micro_fusion counts the pair once at its front end (issue width, retired uops) and both uops still take their execution ports. The documented RIP-relative + immediate exception stays two front-end micro-ops |
| stores execute as store-address and store-data micro-ops | M Section 3.4.2.1 | one UOP_STORE on the store port | Golden Cove's STORE row is the address ports and STORE_DATA the data ports; the out-of-order core issues the second slot without a second front-end slot. A RIP-relative store with an immediate is the documented exception and counts both front-end slots. Skymont's workbook states no split, so its model keeps one store uop |
| macro-fusion: CMP/TEST/AND + any Jcc; ADD/SUB/CMP + Jcc cond 2..7 and 12..15; INC/DEC + Jcc 4,5 and 12..15 | M Section 3.4.2.2 and Table 3-1/Table 3-2 (p. 3-12..3-14) | no macro-fusion: the flag-setting instruction and the Jcc were two uops with a FLAGS dependence | the Jcc is marked FUSE_MACRO; a core whose profile states macro_fusion drops it from the issue width, ports and retired uops. The flags dependency and the fused pair's completion are the flag-setting uop's. A memory-immediate comparison does not macro-fuse |
| no other split | M Section 3.4.2.1 lists only stores and load+op as micro-fusions | - | - |

The generic table `params/isa/x86_64_generic.yaml` carries the 1.14.16
values with both rules off; every x86-64 result of 1.14.16 is reproduced
byte for byte when a run selects it.

**What the model cannot express**

- Golden Cove move elimination: a register move has latency 0, but the
  five ALU ports give at most five per cycle; the document's allocation
  width gives six.
- Golden Cove's 512-bit forms: p5 carries 512-bit FMA on server parts and
  the 256/512-bit unit counts differ; the class set is width-agnostic, and
  the kernels here are scalar or 128-bit. The p1 "INT ALU" footnote and the
  512-bit restrictions are not modelled.
- Golden Cove CMOV: the server document gives throughput 0.5 (two per
  cycle); uops.info measured 1.0. The profile follows the server document.
- Golden Cove conversions are two uops on different ports in uops.info;
  PIMID emits one uop on p0 with the result latency.
- Golden Cove integer divide latency is operand-dependent (uops.info's
  quotient 14, remainder 18); one class value, 18, with the documented
  throughput 10.
- Skymont's Jcc: the workbook gives throughput 0.5 (two per cycle); Chips
  and Cheese report a third branch port for not-taken branches. The class
  uses two ports to match the workbook's throughput.
- Skymont's integer divide is a 9-41 cycle range at 4.5-20.5 cycles
  throughput; the profile takes the upper bounds (41, occupancy 19).
- Skymont's packed-integer multiply: PMULLW/PMULHW are 3 cycles at 0.25
  throughput, PMULLD 4 at 0.5; one VECMUL entry takes the first.
- Skymont's conversions are 5 cycles one way and 7 the other; one CONVERT
  entry takes 7.
- Skymont is an out-of-order core; its timings execute on PIMID's
  in-order scoreboard, which is the run's core model, not Skymont's
  scheduler.
- (1.14.20) `vcvtph2ps` (VEX 0F 38 13) and `pmaddubsw` / `vpmaddubsw` (0F 38 04) have decoder entries of
  their own; before, both fell to the approximate vector-ALU entry. `vcvtph2ps` is a conversion (profile class
  CONVERT, counted with the FP instructions); `pmaddubsw` is a packed-integer multiply (VECMUL, as `pmaddwd`,
  counted in `mixMul`, not `mixFp`). No kernel under `benchmarks/pim_kernels/` contains either instruction.
- Load-to-use, store forwarding, bank conflicts and the memory hierarchy
  are the cache model's, not the profile's. The LOAD/STORE rows carry the
  pipeline port only.

### RV64: SpacemiT X60 (in-order)

Ports: p0/p1 the two integer execution pipes (IEUA and IEUB; p0 also takes
the branch and integer-divide operations), p2/p3 the two load/store pipes
(scalar loads and stores dual-issue), p4 the FP pipe. That is the five
pipelines the LLVM X60 model names; they fit in the in-order core's eight
port slots.

| class | latency | ports | occupancy | acc |
|---|---|---|---|---|
| ALU | 1 | p0,p1 | 0 | 0 |
| MOV | 1 | p0,p1 | 0 | 0 |
| LEA | 1 | p0,p1 | 0 | 0 |
| IMUL | 5 | p0,p1 | 0 | 0 |
| IMULH | 6 | p0,p1 | 0 | 0 |
| IDIV | 20 | p0 | 19 | 0 |
| FADD | 4 | p4 | 0 | 0 |
| FMUL | 4 | p4 | 0 | 0 |
| FDIV | 15 | p4 | 14 | 0 |
| FMA | 5 | p4 | 0 | 0 |
| VECMOV | 6 | p0,p1,p4 | 0 | 0 |
| VECALU | 4 | p4 | 0 | 0 |
| BRANCH | 1 | p0 | 0 | 0 |
| NOP | 1 | p0,p1 | 0 | 0 |
| FENCE | 1 | p0,p1 | 0 | 0 |
| GENERIC | 1 | p0,p1 | 0 | 0 |
| FADDS | 4 | p4 | 0 | 0 |
| FADDD | 5 | p4 | 0 | 0 |
| FMULS | 4 | p4 | 0 | 0 |
| FMULD | 5 | p4 | 0 | 0 |
| FMAS | 5 | p4 | 0 | 0 |
| FMAD | 6 | p4 | 0 | 0 |
| FDIVS | 15 | p4 | 14 | 0 |
| FDIVD | 22 | p4 | 21 | 0 |
| FSQRTS | 15 | p4 | 14 | 0 |
| FSQRTSD | 22 | p4 | 21 | 0 |
| CONVERT | 6 | p0,p1,p4 | 0 | 0 |
| FCMP | 6 | p4 | 0 | 0 |
| LOAD | 1 | p2,p3 | 0 | 0 |
| STORE | 1 | p2,p3 | 0 | 0 |

Sources: the LLVM X60 model (commit `3516ad05`) for every row; its header
names the C908 documentation and experiments on a BPI-F3 board. PR #144730
measured the load, store and atomic rows on that board; the arithmetic and
FP rows rest on the C908 documentation and llvm-exegesis (PR #137343). The
integer divide row keeps the C908 worst case (X-form 20, W-form 12) because
the hardware probe measured 3-4 cycles (PR #137343 discussion). `IMUL` is
the 5-cycle MUL; `IMULH` is the 6-cycle MULH/MULHSU/MULHU. `VECMOV` and
`CONVERT` take the larger of the two directions (FP-to-integer 6 cycles,
integer-to-FP 4). No row carries `acc`: neither source states an
accumulator-forwarding path.

### RV64: SiFive P550 (out-of-order)

Ports: p0-p2 the three integer pipes (IEXQ0/1/2; p0 also takes branches,
p2 the multiply and divide operations), p3/p4 the two FP pipes (FEXQ0/1;
p4 also takes FP divide and square root), p5 the load pipe and p6 the store
pipe. That is the seven pipelines the LLVM P500 model names.

| class | latency | ports | occupancy | acc |
|---|---|---|---|---|
| ALU | 1 | p0,p1,p2 | 0 | 0 |
| MOV | 1 | p0,p1,p2 | 0 | 0 |
| LEA | 1 | p0,p1,p2 | 0 | 0 |
| IMUL | 3 | p2 | 0 | 0 |
| IMULH | 3 | p2 | 0 | 0 |
| IDIV | 35 | p2 | 34 | 0 |
| FADD | 4 | p3,p4 | 0 | 0 |
| FMUL | 4 | p3,p4 | 0 | 0 |
| FDIV | 19 | p4 | 18 | 0 |
| FMA | 4 | p3,p4 | 0 | 0 |
| VECMOV | 2 | p2,p3,p4 | 0 | 0 |
| VECALU | 2 | p3,p4 | 0 | 0 |
| BRANCH | 1 | p0 | 0 | 0 |
| NOP | 1 | p0,p1,p2 | 0 | 0 |
| FENCE | 1 | p0,p1,p2 | 0 | 0 |
| GENERIC | 1 | p0,p1,p2 | 0 | 0 |
| FADDS | 4 | p3,p4 | 0 | 0 |
| FADDD | 4 | p3,p4 | 0 | 0 |
| FMULS | 4 | p3,p4 | 0 | 0 |
| FMULD | 4 | p3,p4 | 0 | 0 |
| FMAS | 4 | p3,p4 | 0 | 0 |
| FMAD | 4 | p3,p4 | 0 | 0 |
| FDIVS | 19 | p4 | 18 | 0 |
| FDIVD | 33 | p4 | 32 | 0 |
| FSQRTS | 18 | p4 | 17 | 0 |
| FSQRTSD | 33 | p4 | 32 | 0 |
| CONVERT | 2 | p2,p3,p4 | 0 | 0 |
| FCMP | 2 | p3 | 0 | 0 |
| LOAD | 1 | p5 | 0 | 0 |
| STORE | 1 | p6 | 0 | 0 |

Sources: the LLVM P500 model (`RISCVSchedSiFiveP500.td` commit `b76d08a8`
and its base `RISCVSchedSiFive8.td`) for every row; Chips and Cheese's
measurement for FP add/multiply/FMA 4 cycles and the L1D; SiFive's product
page and 8MC data sheet for the thirteen-stage, triple-issue pipeline. The
occupancy is the model's release interval minus one (IDIV 34, FDIVS 18,
FDIVD 32, FSQRTS 17, FSQRTSD 32). No row carries `acc`: no P550 source
states an accumulator-forwarding path.

### AArch64: Arm Cortex-A520 (in-order)

Ports: p0/p1 the two integer ALU pipes, p2 the MAC pipe (also the single
VMAC0 pipe), p3 the DIV and VMC pipe (integer divide and FP divide/square
root), p4 the Load/Store pipe (stores and one load per cycle), p5 the Load
pipe, p6 the VALU0 pipe, p7 the Branch and PAC pipe. The A520 shares a VPU
between the cores of a complex; the table is the single-core figure.

| class | latency | ports | occupancy | acc |
|---|---|---|---|---|
| ALU | 1 | p0,p1 | 0 | 0 |
| MOV | 1 | p0,p1 | 0 | 0 |
| LEA | 1 | p0,p1 | 0 | 0 |
| IMUL | 4 | p2 | 1 | 0 |
| IMULH | 6 | p2 | 3 | 0 |
| MAC | 4 | p2 | 1 | 2 |
| IDIV | 20 | p3 | 19 | 0 |
| FADD | 4 | p6 | 0 | 0 |
| FMUL | 4 | p2 | 0 | 0 |
| FDIV | 13 | p3 | 4 | 0 |
| FMA | 4 | p2 | 0 | 0 |
| VECMOV | 3 | p6 | 0 | 0 |
| VECALU | 4 | p6 | 0 | 0 |
| BRANCH | 1 | p7 | 0 | 0 |
| NOP | 1 | p0,p1 | 0 | 0 |
| FENCE | 1 | p0,p1 | 0 | 0 |
| GENERIC | 1 | p0,p1 | 0 | 0 |
| FADDS | 4 | p6 | 0 | 0 |
| FADDD | 4 | p6 | 0 | 0 |
| FMULS | 4 | p2 | 0 | 0 |
| FMULD | 4 | p2 | 0 | 0 |
| FMAS | 4 | p2 | 0 | 0 |
| FMAD | 4 | p2 | 0 | 0 |
| FDIVS | 13 | p3 | 4 | 0 |
| FDIVD | 22 | p3 | 9 | 0 |
| FSQRTS | 14 | p3 | 4 | 0 |
| FSQRTSD | 25 | p3 | 9 | 0 |
| CONVERT | 4 | p6 | 0 | 0 |
| FCMP | 1 | p6 | 0 | 0 |
| LOAD | 1 | p4,p5 | 0 | 0 |
| STORE | 1 | p4 | 0 | 0 |

Sources: Table 3-3 note 1 (integer MAC accumulator forwarding, p. 15);
Table 3-11 (p. 24-25); Table 3-12 (p. 25); Table 3-6/3-7 (p. 18-21);
Table 4-1 (cache latencies, p. 77). The A520's FP classes carry no `acc`:
the guide states accumulate forwarding only for integer MAC operations.

### AArch64: Arm Cortex-X925 (out-of-order)

Ports: p0-p2 Branch 0/1/2, p3-p8 Integer Single-Cycle 0..5, p9 Integer
Single/Multi-Cycle 0, p10 Integer Single/Multi-Cycle 1, p11-p12 Load/Store
0/1 (store address generation), p13-p14 Load 2/3, p15-p16 Store data 0/1,
p17-p22 FP/ASIMD 0..5. That is all 23 issue pipelines of Figure 2-1 and
Table 2-1. PIMID's out-of-order PE size is still the run's YAML (issue
width, ROB, queues); the profile sets only the execution pipes.

| class | latency | ports | occupancy | acc |
|---|---|---|---|---|
| ALU | 1 | p3-p10 | 0 | 0 |
| MOV | 1 | p3-p10 | 0 | 0 |
| LEA | 1 | p3-p10 | 0 | 0 |
| IMUL | 2 | p3,p5,p7,p9 | 0 | 0 |
| IMULH | 3 | p3,p5,p7,p9 | 0 | 0 |
| MAC | 3 | p3,p5,p7,p9 | 0 | 1 |
| IDIV | 20 | p9 | 19 | 0 |
| FADD | 2 | p17-p22 | 0 | 0 |
| FMUL | 3 | p17-p22 | 0 | 0 |
| FDIV | 8 | p18 | 0 | 0 |
| FMA | 4 | p17-p22 | 0 | 2 |
| VECMOV | 2 | p17-p22 | 0 | 0 |
| VECALU | 2 | p17-p22 | 0 | 0 |
| BRANCH | 2 | p0-p2 | 0 | 0 |
| NOP | 1 | p3-p10 | 0 | 0 |
| FENCE | 1 | p3-p10 | 0 | 0 |
| GENERIC | 1 | p3-p10 | 0 | 0 |
| FADDS | 2 | p17-p22 | 0 | 0 |
| FADDD | 2 | p17-p22 | 0 | 0 |
| FMULS | 3 | p17-p22 | 0 | 0 |
| FMULD | 3 | p17-p22 | 0 | 0 |
| FMAS | 4 | p17-p22 | 0 | 2 |
| FMAD | 4 | p17-p22 | 0 | 2 |
| FDIVS | 8 | p18 | 0 | 0 |
| FDIVD | 13 | p18 | 0 | 0 |
| FSQRTS | 9 | p18 | 0 | 0 |
| FSQRTSD | 14 | p18 | 0 | 0 |
| CONVERT | 3 | p17-p22 | 0 | 0 |
| FCMP | 2 | p17,p18 | 0 | 0 |
| LOAD | 1 | p11-p14 | 0 | 0 |
| STORE | 1 | p11,p12 | 0 | 0 |
| STORE_DATA | 1 | p15,p16 | 0 | 0 |

Sources: Table 3-3 (ALU, p. 15-16); Table 3-4 and note 2 (multiply,
multiply-accumulate and divide, p. 16); Table 3-7 (loads, p. 18-19);
Table 3-8 (stores and the address/data split, p. 20); Table 3-11 and note 2
(FP arithmetic, multiply, FMA 4(2), divide and square root, p. 21-22);
Table 3-12 (FP convert and compare, p. 22-23); Table 3-16 (ASIMD,
p. 26-28). FP divide and square root take one instruction per cycle in the
guide's throughput column, so their occupancy is 0. (1.14.18) FDIVD, FSQRTS
and FSQRTSD are the values measured on a GB10 system (13, 9, 14), above the
guide's 12, 8 and 12; FDIVS is the guide's 8, which the measurement
matched, as did the one-per-cycle FP divide throughput. The guide's accumulator
sentences are quoted in `params/isa/aarch64.yaml`.

### x86-64 fences, flushes and the 0F AE group

(1.14.20) The x86-64 decoder decodes the `0F AE` opcode group by ModRM.reg and ModRM.mod. Before, every form of the
group fell to the decoder's generic vector-ALU fallback (a vector ALU micro-op, and a load for a memory operand), so a
fence cost one cycle and gave no ordering. Now:

| Encoding | Instruction | Micro-ops |
|----------|-------------|-----------|
| `0F AE /5`, mod 3 | LFENCE | one fence micro-op |
| `0F AE /6`, mod 3 | MFENCE | one fence micro-op |
| `0F AE /7`, mod 3 | SFENCE | one fence micro-op |
| `0F AE /7`, memory | CLFLUSH | one store-like micro-op |
| `66 0F AE /7`, memory | CLFLUSHOPT | one store-like micro-op |
| `66 0F AE /6`, memory | CLWB | one store-like micro-op |
| `0F AE /0`, `/4`, `/6`, memory (also `REX.W`) | FXSAVE, XSAVE, XSAVEOPT | one microcoded micro-op |
| `0F AE /1`, `/5`, memory (also `REX.W`) | FXRSTOR, XRSTOR | one microcoded micro-op |
| `0F AE /2`, memory (also VEX) | LDMXCSR | one load |
| `0F AE /3`, memory (also VEX) | STMXCSR | one store |

The register form of `/5` is LFENCE and the memory form XRSTOR; the decoder tells them apart by ModRM.mod. The
F3, F2 and 66 forms of the group (RDFSBASE, WRFSBASE, UMONITOR, UMWAIT, TPAUSE, INCSSP, PTWRITE, CLRSSBSY) and the
`0F C7` XSAVEC, XSAVES and XRSTORS keep the generic decode. A lock-prefixed or atomic instruction keeps the
serialising fence micro-op of the earlier releases.

What each core model does with the kinds:

| Kind | Out-of-order core | In-order core | ALU core |
|------|-------------------|---------------|----------|
| LFENCE | Completes when every earlier micro-op has (the last in-order retirement of the reorder buffer); no later micro-op dispatches before then. Memory ordering is not touched. | It issues once every earlier micro-op has completed, and nothing after it issues before it has. | One instruction. |
| MFENCE | Completes when every earlier load has returned and every earlier store has been written (the store queue drained); later loads and stores dispatch after it; other micro-ops are not held. | Completes when the in-order memory pipeline is empty; later accesses start after it. | One instruction. |
| SFENCE | Completes when every earlier store has been written; a later store takes a store-queue entry only after it; later loads are not held. | As MFENCE: the core has one in-order memory pipeline. | One instruction. |
| CLFLUSH, CLFLUSHOPT, CLWB | A store-like micro-op: it takes a store-queue entry and completes after its own latency and its residual cost, so a later MFENCE or SFENCE waits for it. | A store-like operation of the memory pipeline. | One instruction. |
| XSAVE, FXSAVE, XSAVEOPT, XRSTOR, FXRSTOR | One microcoded micro-op that holds the issue stage for the residual cost. | The same, in order. | One instruction. |
| LDMXCSR, STMXCSR | One load or store. | One load or store. | One instruction and one access. |

A flush (`CLFLUSH`, `CLFLUSHOPT`, `CLWB`) is a store-like micro-op that occupies a store-queue entry and its
residual cost (and waits on later `MFENCE`/`SFENCE` instructions). Since 1.14.27, QEMU checks the 1-byte
effective address (same fault and permission checks as a load, functionally still a no-op) and delivers the
addressed line to the core model separately from loads and stores (so it does not increment load counts or fill
caches). Under `system.hosts[].cache_flush: model` (the default), `CLFLUSH` and `CLFLUSHOPT` invalidate the line
across every cache level of every core on the host and write back a modified copy to memory once; `CLWB` writes
back a modified copy once and leaves the line clean in place. Under `cache_flush: ignore` (or when an older
emulator build delivers no flush address, printed once), host caches are left untouched while keeping the same
pipeline cost; runs with zero flushes emit no extra output and behave identically to before. XSAVE, XRSTOR and
their FX forms remain reported without any access (QEMU's helper writes and reads the area), so the area is not
charged to the cache model and the instruction has no load or store micro-op; a decoded load or store would find
no address on every execution. The ALU core reads only a block's instruction count and its accesses, so a fence or
flush costs the one instruction it is and has no residual cost.

`fence_cycles` is the residual cost of each kind beyond what those waits produce, in cycles per instruction, in the
`in_order` and `ooo` tables of `params/isa/x86_64.yaml` (`lfence`, `mfence`, `sfence`, `clflush`, `clflushopt`, `clwb`,
`xsave`, `xrstor`; 0..65535; a kind that is not listed costs 0). A run sets it with
`pim.pe.isa_profile.<model>.fence_cycles.<kind>`. The shipped values are all 0: no source cited in
[sources.md](sources.md) states a value for these instructions, and none is assumed.

`PIMID_DEBUG_CHECKS=1` prints one `[fence census]` line at the end of an x86-64 run: the explicit fences and flushes
decoded (once per translated block) and executed by a core model, per kind, and the atomic fences of the earlier
path.

### Micro-op rules and what the model cannot express

The decoders turn the reference cores' micro-op rules into micro-ops where
the DynUop form can carry them: an integer `LDP`/`STP` is one memory
operation and a SIMD&FP pair two (aarch64_decoder.h); a load or store with
writeback emits the access plus an ALU uop for the base; a register-offset
address is a second address source of the same load/store micro-op (one
memory access, no extra uop); an FMA
reads three sources (the aarch64 decoder also reads the destination of
`FMLA`/`FMLS`); an atomic is a load, the compute and a store; a fence is a
serializing fence uop; and a load's result is timed by the cache model, not
by a per-class latency. On rv64 a load or store is one micro-op and one
QEMU memory callback; neither the X60 nor the P550 source gives a store
address/data split, an AMO split or an LR/SC split, so an AMO keeps the
load+compute+store form that keeps QEMU's memory accesses equal. The X60
LSU dual-issues scalar loads and stores; the P550 has one load AGU and one
store AGU. A RISC-V address is base + immediate, so there is no
register-offset form to charge as an extra uop.

What the profiles do not express:

- Dual-issue pairing rules that are not port exclusions: the A520's issue
  queue (three entries, at most two ALU, two load, one store and two VPU
  operations co-issued per cycle; Section 4.1, p. 72), the X925's dispatch
  limits (10 MOPs and 20 uOPs per cycle, at most 9 S/B, 3 M, 9 V and 8 L
  uOPs; Section 4.1, p. 54), the X60's two-in-order-issue pairing beyond
  its single ports, and the P550's three integer and two FP pipes as one
  issue per port per cycle. PIMID models a port as
  one uop per cycle and the core's issue width; the pairing and dispatch
  group rules are coarser.
- The A520's second VPU issue slot: the guide's two-core complex has VALU0
  and VMAC0 (and VALU1/VMAC1 in the 2x128-bit configuration); the
  single-core model gives the VALU pipe p6 and the MAC/VMAC pipe p2, so one
  FP arithmetic operation and one MAC can co-issue, but two VALU-class
  operations cannot. Eight ports also merge the A520's integer MAC with
  VMAC0 (p2) and its integer DIV with VMC (p3); the guide lists them as
  separate pipelines.
- The A520 merged core: two A520 cores can share the vector/FP datapath
  (and the L2 TLB). The profile is the single-core figure; a merged pair's
  VPU contention between cores is not modelled.
- AArch64 shift/extend ALU forms: the reference tables give 1-2 cycles for
  extended and shifted ALU forms; the shared `ALU` class uses the basic ALU
  latency. The A520/X925 W-form and X-form integer multiply/MAC also share
  one class, which takes the X-form latency.
- Variable-latency units: integer divide on every reference core and FP
  divide/square root on the X60 and the P550 are data-dependent. The table
  entry is the documented maximum, and the occupancy is the corresponding
  maximum repeat interval. A dependent chain of short divisions runs faster
  than the table.
- The load-to-use path: PIMID times a load as issue + L1 hit latency (the
  cache model's `getHitLatency`) and the profile's LOAD port; A520 publishes
  a 2-cycle L1 load (2 best case, 4 normal; Table 4-1), X925 4 cycles
  (5 for a literal load), the X60 model 3 cycles and the P550 measurement
  3 cycles. The profile's LOAD latency is not a load-to-use field; PIMID
  does not model the pointer-chasing forwarding path or the A520/X925
  alignment penalties, and does not change its cache model.
- Register-file forwarding details (A520's VALU/MAC forwarding, X925's
  forwarding regions of Section 4.6, the X60's and P550's bypass networks)
  beyond the FMA and MAC accumulator fields; the X925's zero-latency MOV
  subset (Section 4.11) is folded into the MOV class. The A520's SIMD MAC
  forwarding (Section 4.7) and the X925's ASIMD MAC notes are vector integer
  MLA/MUL behavior; the decoder's `VECALU` class does not separate those
  forms, so they carry no acc.
- Store micro-op split: the X925 splits a store MOP into store address and
  store data uOPs. The decoder still emits one UOP_STORE (so QEMU's memory
  callbacks and `memMismatch` stay one for one); the out-of-order core
  charges the second issue on the `STORE_DATA` pipes for a profile that
  names them. The A520, the X60 and the P550 keep one store micro-op: their
  public sources give no address/data split.
- Units with a throughput below one instruction per pipe that the class set
  does not separate: the X925's ASIMD FP divide (1/2 to 1/8) and structure
  stores, and the A520's ASIMD divides, load/store multiple and crypto
  units, are carried by `VECALU`, `STORE` or `VECMOV` rows whose other
  members are pipelined, so those rows keep occupancy 0. The scalar divide
  and square-root rows above carry the table's own throughput.
- The A520 and X925 instruction fusion pairs (AES, CMP+B.cond, MOVPRFX,
  NOP+instruction) are not modelled; the decoder emits the instructions
  separately.
- The exact ROB/queue sizes of the reference cores: core size stays the
  run's configuration for every ISA. The X925 is 10 MOPs wide; PIMID's
  out-of-order PE width is read from its YAML.

The OpenMP runtime's entry points are read the same way on every ISA: the
team size of `GOMP_parallel` is the third integer argument (`%rdx` on x86-64,
`a2` on rv64, `x2` on aarch64), and the return address the implicit-barrier
check reads is the word at the stack pointer on x86-64 and `ra` on rv64 or
`x30` on aarch64. The futex operation number is masked with `0x7f` on all
three, which drops `FUTEX_PRIVATE_FLAG` and `FUTEX_CLOCK_REALTIME` as the
guest issues them. The raw clone argument order differs (x86-64 passes
`child_tid` fourth and the thread pointer fifth; rv64 and aarch64 pass the
thread pointer fourth and `child_tid` fifth), so the clear-tid word of
`CLONE_CHILD_CLEARTID` is taken from the ISA's own argument.

A RISC-V spin-wait uses Zihintpause's `pause` (`0x0100000F`), the ISA's
spin-loop hint: QEMU executes it as a no-op and the decoder classifies it as a
NOP, as the x86-64 decoder classifies `PAUSE` (`F3 90`). (1.14.15) AArch64
uses `YIELD`, decoded as a NOP the same way. The marker below is a separate
HINT and is not confused with either.

### Magic-op marker and register map

PIMID's in-guest runtime ops -- ROI markers, MPI registration/send/receive,
scratchpad transfers and the runtime primitives -- are carried by one marker
instruction the plugin recognizes at execution time. On x86-64 it is
`xchg %rcx,%rcx`; on RISC-V it is the HINT `addi x0, t0, 0` (rd = x0: no
architectural effect; the unprivileged ISA reserves the rd = x0 HINT encodings
with rs1 != x0 for custom use); (1.14.15) on AArch64 it is `HINT #126`
(`0xD5032FDF`), an imm7 value the Arm ARM leaves unallocated and QEMU executes
as a NOP. The op code travels in one fixed register, and the plugin reads the
guest's registers by name:

| x86-64 | rv64 | aarch64 | use |
|---|---|---|---|
| `%rcx` | `t0` (x5) | `x9` | the magic op code (read at the marker, so runtime-built values work) |
| `%rdx` | `t1` (x6) | `x10` | the marker's second argument: MPI parameter block, SPM message, runtime value |
| `%rsp` | `sp` (x2) | `sp` | the thread's stack pointer at `roi_begin` |
| `%rdi` | `a0` (x10) | `x0` | the first integer argument (`omp_set_num_threads`) |
| `%rdx` | `a2` (x12) | `x2` | the third integer argument (`GOMP_parallel`'s team size), a C argument, not the marker's |
| `[%rsp]` | `ra` (x1) | `x30` | the return address at a runtime entry point (x86-64 keeps it on the stack) |

The hooks write only the op and argument registers, and the inline assembly
writes them explicitly (`mv t1, ...; mv t0, ...; addi x0, t0, 0` on RISC-V,
`mov x10, ...; mov x9, ...; hint #126` on AArch64), so every inlined copy
places the values before the marker; `sp`, `a0`/`x0`, `a2`/`x2` and `ra`/`x30`
are read by the plugin and left to the guest. The AArch64 registers are
caller-saved and avoid x16/x17/x18 (the intra-procedure-call scratch
registers), x29 (the frame pointer) and x30 (the link register). Guest
syscall numbers the plugin interprets come from a per-ISA table, whose
aarch64 column is the cross compiler's `sys/syscall.h`: the x86-64 values are
unchanged, rv64 and aarch64 use Linux's asm-generic table, and calls
asm-generic does not define (`open`, `stat`, `lstat`, `fork`, `gettimeofday`,
`time`, `timer_create`, ...) never match. `-tsc-step`'s fixed counter is
carried into the RISC-V guest's `time`, `cycle` and `instret` reads (QEMU
patch 0017) and into the AArch64 guest's `CNTVCT_EL0`/`CNTVCTSS_EL0` reads
(QEMU patch 0018), which glibc reads directly and through emulated paths.

## Compute unit scaling factors

`compute_unit` accepts design-point knobs for processing-using-memory (PUM) and
processing-near-memory (PNM) sweeps:

```yaml
system:
  devices:
    - name: device
      pim:
        pe:
          type: alu_core
          compute_factor: 10.0    # cycles per op (e.g. tRAS-scale for PUM)
          access_factor: 0.0      # memory access cost scale (0 = free local access)
          throughput_factor: 1.0  # issue throughput scale
          bit_serial: false       # datapath: false = bit-parallel (default), true = bit-serial
          operand_width: 32       # operand bit-width (affects cycles only when bit_serial: true)
          energy_factor: 1.0      # per-op energy scale for reporting only
```

`compute_factor`, `access_factor`, and `throughput_factor` scale the simulated
cycles; `energy_factor` scales reported energy only. `bit_serial` selects the
datapath model and, together with `operand_width`, sets how operand width affects
compute cost:

- **`bit_serial: false` (default -- bit-parallel):** a full-width ALU processes
  any operand in one step, so `operand_width` does **not** affect cycles (it is
  descriptive). This is backward-compatible -- existing configs are unchanged.
- **`bit_serial: true` (bit-serial PUM):** a W-bit operation costs ~W bit-steps,
  so compute cost scales linearly with `operand_width` (`operand_width: 32` is
  ~32x a single-bit op; `operand_width: 1` is the bit-serial primitive). Use this
  to model processing-using-memory (PUM) datapaths; `compute_factor` sets the
  per-bit-step cost.

### Class-aware cost: `pim.pe.compute_unit` (1.14.20)

The cost above is uniform: every instruction costs `compute_factor / throughput_factor` cycles, so a 256-bit
vector multiply costs what an integer add costs and the width of the datapath never changes a run time.
`pim.pe.compute_unit.model: class` costs each instruction by its class and the width of its operands instead:

```yaml
system:
  devices:
    - name: device
      pim:
        pe:
          type: alu_core
          operand_width: 128             # the unit is operand_width x lanes bits wide
          compute_unit:
            model: class                 # uniform (the default) | class
            preset: unit                 # a file under params/compute_unit/ (default: unit)
            cycles: {int_mul: 3, fp_fma: 4}   # per-class overrides of the preset (cycles per pass)
```

- **The cost of a block** is `compute_factor / throughput_factor x` the sum over its instructions of
  `passes x cycles[class]`; `cycles[class]` is the cost of one pass of the unit through an instruction of that
  class. Everything else in the cost (the carried fraction, the soft-float charge, the memory cost) is as in the
  uniform cost.
- **Passes.** A V-bit vector operation on a W-bit unit takes `ceil(V / W)` passes; a scalar operation takes one.
  W is `pim.pe.operand_width x pim.pe.lanes`: the two keys that already size the datapath in the power and area
  model, so the timing and the power description cannot disagree about the width (a second width key would let
  them, as `element_bits` did). A 256-bit operation takes two passes on a 128-bit unit, one on a 256-bit unit and
  eight on the default 32-bit unit. With this model `lanes` therefore speeds the unit up by itself (the
  warning about `lanes` without `throughput_factor` does not apply); leave `throughput_factor` at 1 unless it is
  meant as a further, uniform divider.
- **V** is the operation's vector width: 128 or 256 bits (the SSE and AVX register width; VEX.L). The scalar
  forms of SSE and AVX operations (`addss`, `cvtsi2ss`, `vfmadd231ss`, `movd`, `roundss`, ...) and every
  general-purpose-register instruction are scalar. There is no 512-bit width: the decoder does not read EVEX.
- **The classes** (the names in `cycles` and in `params/compute_unit/*.yaml`):

  | Class | Instructions |
  |---|---|
  | `int_alu` | integer add, subtract, logic, compare, shift, `lea`, `cmov`, `setcc`; packed-integer add, compare, min/max, logic, shift, blend |
  | `int_mul` | `imul`, `mul`, `pdep`, `pext`; packed-integer multiply (`pmullw`, `pmuludq`, `pmaddwd`, `pmaddubsw`, `pmulld`, `pmulhrsw`) |
  | `int_div` | `div`, `idiv` |
  | `fp_add` | add, subtract, min, max, compare, round, horizontal add, x87 |
  | `fp_mul` | multiply |
  | `fp_fma` | fused multiply-add and multiply-subtract, `dpps`, `dppd` |
  | `fp_div` | divide, square root |
  | `shuffle` | unpack and pack, `pshufd`, `pshufb`, `shufps`, `palignr`, the `vperm` forms, `vinsert`, `vextract`, `pinsr`, `pextr`, broadcast from a register |
  | `convert` | `cvt*` (integer and floating point, single and double), `vcvtph2ps`, `vcvtps2ph`, `pmovsx`, `pmovzx` |
  | `move` | `mov`, `movaps`, `movups`, `movdqa`, `movdqu`, `movd`, `movq`, `push`, `pop`, string moves, broadcast from memory |
  | `branch` | `jcc`, `jmp`, `call`, `ret` |
  | `other` | `nop`, fences, and every instruction the decoder does not classify |

  The classes are the compute unit's own, not the micro-op profile's (a shuffle and a packed-integer add share the
  `VECALU` profile class and are costed apart here). The mapping is `external/zsim/src/x86_cu_class.h`; an
  instruction form the decoder does not recognise is `other`, or `int_alu` when it is a vector instruction.
- **What is priced.** The instruction's compute cost. A load or a store still pays `access_factor` and the
  memory or scratchpad path on top, as under the uniform cost (a `movaps` load is one `move` plus its access).
  Injected timing charges (barrier, launch) and blocks the decoder did not take (more than 1024 instructions)
  are priced at one cycle per instruction, as under the uniform cost.
- **Presets.** `params/compute_unit/unit.yaml` (the default) costs every class at one cycle per pass: it is the
  uniform cost's own rule written per class, so `model: class` with it differs from `model: uniform` only through
  the width rule. It is not a published unit. No per-class cycle count of a published processing-in-memory
  compute unit (HBM-PIM / FIMDRAM, AiM, UPMEM) is cited in this repository ([sources.md](sources.md#compute-unit-class-model-11421)),
  so no preset for them is shipped: state a unit's table with `cycles`, or add a file of the shape of `unit.yaml`
  beside it and name it with `preset`.
- **Refused.** `model: class` needs `pim.pe.type: alu_core` and `pim.pe.isa: x86_64` (the classes come from the
  x86-64 decoder) and refuses `bit_serial: true` (a bit-serial unit scales an operation with its width in time,
  the class model in passes). `preset` and `cycles` without `model: class`, a class name that does not exist and
  a negative cost are refused.
- **Output.** The run prints a `[config]` line with the resolved width and table. Each compute-unit core
  reports `cuInstrs<Class>` (its instructions by class), `cuExtraPasses` (the passes beyond one that wide
  operations took) and `cuUncounted` (instructions priced without a class), all ROI-relative.
- **At the default nothing changes.** `model: uniform` emits nothing to the simulator, builds no table, adds no
  statistic and decodes as before; the run is bit-identical to a build without the key.

### Address translation: `pim.pe.translation` (1.14.21)

An `alu_core` PE addresses memory directly: an access costs its own access charge and the memory interface's price of reaching the
line. `pim.pe.translation.enabled: true` puts what a PE with virtual memory has in front of that: each load and store goes through a
64-entry data TLB (a second level is a preset away), and a miss walks x86-64 page tables whose reads and accessed/dirty-bit writes
go through the PE's own memory interface, so the device's memory and network price them like any other access. Walk caches skip the
upper levels, the tables' pages are placed by `page_table` (spread over every unit, in each PE's own unit, or in one), and
`faults: replay` makes a first touch of a page cost a report, a service and a replay time the run states.

- **Scope.** SE mode and `alu_core` PEs; the in-order and out-of-order PEs, the host cores and OS mode (where the PEs translate
  through the guest's own page tables) are refused. The data access keeps its guest address, so the scratchpad and stack windows,
  the per-rank image and the measured data statistics are as without translation. There is no instruction TLB.
- **Output.** A `[config]` line, `[xlate]` lines at the end of the run (one per PE and the total), each PE's `xl*` counters, the
  memory interfaces' `pageWalk*` lines, and the TLBs' and walk caches' CACTI arrays in the power report.
- **At the default nothing changes.** Without the block nothing is emitted to the simulator, no structure is built, no statistic is
  added and no array is priced; the run is bit-identical to a build without the feature.

The model, the keys, the placement, the counters, the power pricing and the limits are in [translation.md](translation.md).

## Memory-level parallelism (MLP)

The analytical NoC model divides per-access latency by an MLP intensity `M`
(`noc.mlp`), 1 by default for every core model. The blocking cores have one access
outstanding; `ooo_core` overlaps its misses itself (L1D fill buffers, load queue,
reorder buffer), so each access is charged in full. Up to 1.14.66 its accesses were
also divided by the number of its L1D fill buffers, which counted the overlap twice.
See [network.md](network.md).

## Fidelity ladder (scalar in-order vs in-order vs out-of-order)

`in_order_core` is a decode-driven **in-order pipeline**: it consumes the decoded
uops (below) and issues them in strict program order, stalling on real
per-instruction RAW dependencies, functional-unit latencies, and
issue-width/port contention -- with no reordering (mechanism details in the
Notes below). Dependency chains it cannot hide push it above one cycle per
instruction on latency-bound kernels (FP-latency-bound stencil), while
dual-issue plus cross-block overlap pulls it below one cycle per instruction on
kernels with exploitable independence (gemv, histogram); it also carries the
cross-PE memory-contention weave (`CoreRecorder`) and pays branch-mispredict
flush bubbles.

The **scalar single-issue in-order PE** is the same core with
`pim.pe.issue_width: 1` and `pim.pe.branch_predictor: none` (next section): one
uop issued per cycle, no branch prediction. It models a programmable PE with
no branch predictor; it is not a renamed IPC = 1 bound, since it keeps every
stall the in-order core models.

`ooo_core` adds out-of-order issue (a 128-entry ROB + reordering on a processing element; the host's window is below; the memory
replay runs an element's micro-ops a second time with the measured latencies, see [memory.md](memory.md)), hiding latency
the in-order core must stall on, so `ooo <= in_order` holds across the kernel
suite (typical gaps 2-3.5x, tracking each kernel's ILP/MLP). Use
`in_order_core` for dependency/issue-accurate in-order timing (scalar or
dual-issue, with or without a predictor), `ooo_core` for the reordered upper
bound, `null_core` for an IPC = 1 control bound.

## Scalar single-issue PE (`issue_width: 1`, `branch_predictor: none`)

```yaml
system:
  devices:
    - name: device
      pim:
        pe:
          type: in_order_core
          issue_width: 1          # one uop issued per cycle
          branch_predictor: none  # pag (default, the core record) | none
```

`pim.pe.branch_predictor` (1.12.1) selects the in-order core's front end:

- `pag` (the default, from the core record `params/core/default.yaml`,
  `in_order.branch_predictor`): the 2-level PAg direction predictor, the
  512-entry BTB and the 16-entry return-address stack described in the Notes.
- `none`: no prediction structure. Fetch always continues at the fall-through
  (static not-taken); nothing is predicted, read or trained. A redirect pays
  the bubble of the stage that first knows its target, with the core record's
  two penalties: a **taken** conditional branch, an indirect jmp/call and a
  return are known at execute and pay the execute-depth flush
  (`in_order.mispredict_penalty_cycles`, 7); a direct call or jmp has its
  target computed by the decoder and pays the decode-depth resteer
  (`in_order.resteer_penalty_cycles`, 4); a not-taken branch is free. The
  counters say so by construction: `mispredBranches == takenBranches`,
  `indirMispreds == indirBranches`, `rasMispreds == rasReturns`,
  `btbMisses == 0`, and the predictor-write counters (`roiBpHistWrites`,
  `roiBpPhtWrites`) stay 0.

The knob applies to `in_order_core` only (refused, rc 2, on any other type:
`ooo_core` always runs its predictor, `alu_core` and `null_core` have none) and
is set per element: `system.devices[].pim.pe.branch_predictor` for a device
(a top-level `pim.pe.branch_predictor` / `pim.pe.issue_width` is the default of
every device node that does not set it, 1.12.2),
`system.hosts[].branch_predictor` for an in-order host (which also takes
`system.hosts[].issue_width`, 1.11.107, so a host can be the scalar PE too;
the flat `host.branch_predictor` / `host.issue_width` of 1.12.2 went with the
flat `scope: cosim` form in 1.12.8).
Issue is per uop, so at width 1 a two-uop x86 instruction takes two issue
slots.

McPAT prices `none` with no predictor (prediction_width 0, no BTB, RAS or
pattern table). With issue width 1 it is the **scalar PE profile**: 1 issue,
1 ALU, 1 MUL, 1 FPU (the FPU goes when `floating_point: false`), no predictor,
at the in-order refill depth (`in_order.mispredict_penalty_cycles`, 7) -- the
profile `simple_core` was priced with, except that its depth was 5. The run
prints `[power] in_order_core: scalar PE profile (...)`.
`PIMID_INORDER_NOBRANCH=1` removes the branch feed in this mode too, which makes
every branch free; do not combine it with `none`.

Under thread-MPI, rendezvous clock jumps (barrier/reduce waits) are applied to
the OOO scheduling window via a drain-then-jump bulk advance (1.9.2); the
formerly-pulled OOO+MPI cell class is fully supported since that release.

## Model boundaries (documented, deliberate)

- **In-order memory is blocking**: one outstanding miss at a time, no
  hit-under-miss MLP. Cross-BBL overlap hides functional-unit and dependency
  latency under L1-hit memory, but DRAM-miss chains stay serialized: the
  `CoreRecorder` weave records accesses into a strictly serial event chain
  (`recordAccess` asserts `startCycle >= prevRespCycle`) and the cache has no
  side-effect-free probe to admit hits-only under a miss, so hit-under-miss
  would need an OOOCoreRecorder-style multi-outstanding weave recorder.
- **Wrong-path effects are front-end only, and only on `ooo_core`**: no
  wrong-path uop executes and no wrong-path data access is made on any core.
  `in_order_core` charges its flush/refill bubble and fetches no wrong path.
  `ooo_core` does fetch the wrong path of a conditional mispredict into the
  L1I until the branch resolves (at most ceil(penalty x fetch width / line
  size) lines: 5 at the core record's 17 cycles x 16 B over a 64 B line), so
  wrong-path lines occupy the L1I and count in its accesses and in the
  contention weave; an indirect or return target miss fetches no wrong path.
- **Timing microarchitecture is fixed per core model** (`ooo_core`: 4-wide;
  a processing element's window is the Westmere-class 128-entry ROB, compile-time
  default, and a host core's is the core record's `ooo_host`, below;
  `in_order_core`: dual-issue default). The `power.mcpat_overrides` keys (`pipeline_depth`, `issue_width`,
  ...) shape the McPAT power/area model only, never cycle timing -- see
  [yaml_reference.md](yaml_reference.md).
- At large working sets, `ooo_core` can legitimately exceed `in_order_core` on
  branch-heavy irregular kernels: its mispredict redirect is resolution-bound
  -- fetch restarts only after the mispredicted branch completes, and the
  redirect then costs the core record's `ooo.mispredict_penalty_cycles` in
  total (17 cycles, 1.12.0) -- so a load-fed mispredict waits out the load's
  DRAM latency and then pays the full redirect, while a shallow in-order pipe,
  already stalled on the same load, adds only its 7-cycle bubble. This is
  physics, not a calibration error.


### The host core's out-of-order window

A host `ooo_core` (system scope: `hosts[]`, and the host of a co-simulation run) is sized from the `ooo_host` section of the core
record `params/core/default.yaml`, as the 4th Gen Xeon Scalable core (Intel Golden Cove) is built:

| Structure | Entries | Source |
|---|---|---|
| Reorder buffer | 512 | 512 entries, up from 352 in Sunny Cove (Chips and Cheese, "Popping the Hood on Golden Cove"; WikiChip) |
| Load queue | 192 | 192 measured on Sapphire Rapids (Chips and Cheese; Intel states 240) |
| Store queue | 114 | WikiChip, Golden Cove |
| Scheduler (instruction window) | 160 | Sunny Cove's size (WikiChip); Intel does not publish Golden Cove's, which is larger |
| L1D fill buffers | 16 | up from 12 (AnandTech, "Golden Cove Microarchitecture (P-Core) Examined") |

A load or store that sends a line request to the next level holds one fill buffer until the line arrives, so the core
overlaps at most 16 line misses (a second access to a line still on its way shares its buffer). `store_buffer: true`
lets a store leave the ROB when it commits and holds its store-queue entry until the line is written, in program order
(the x86 memory model); `false` keeps the ROB entry until the write, as the model did before. The Westmere-class core
this model began with is `rob_entries: 128`, `load_queue_entries: 32`, `store_queue_entries: 32`,
`scheduler_entries: 36`, `l1d_fill_buffers: 0` (unlimited) and `store_buffer: false`; set those values in the record to run
it. A processing element's out-of-order core keeps that Westmere-class window, with 10 L1D fill buffers (`ooo.l1d_fill_buffers`:
Nehalem / Westmere, Intel 64 and IA-32 Architectures Optimization Reference Manual 248966-025, Table 2-7 and sec.
2.3.5); the DRAM replay holds its line misses to the same count. McPAT prices the host core with the same
reorder buffer, scheduler and load/store queue sizes.

### The host core's L2 prefetchers

A host `ooo_core` has the two L2 hardware prefetchers that the Intel 64 and IA-32 Architectures Optimization Reference
Manual (248966-048, "Data Prefetch to the L2 and Last Level Cache", p. 2-17) describes, sized from the `host_prefetch`
section of the core record. They sit between the core's L1D and its L2 (`<host>_l2pf` in the generated ZSim
configuration) and see every L1D request that goes to the L2, loads and stores:

| Parameter | Value | Source |
|---|---|---|
| Streams | 32 | "Detects and maintains up to 32 streams of data accesses"; one forward and one backward stream per 4 KB page |
| Distance | 20 lines | "The streamer can run up to 20 lines ahead of the load request" |
| Prefetches per L2 lookup | 2 | "The streamer may issue two prefetch requests on every L2 lookup" |
| Spatial prefetcher | on | completes "every cache line fetched to the L2 cache with the pair line that completes it to a 128-byte aligned chunk" |
| Superqueue entries | 48 | an L2 miss holds one until its line arrives; 48 on Golden Cove, up from 32 (Chips and Cheese, "Popping the Hood on Golden Cove", which also notes that superqueue entries can be held by prefetch requests) |

- **Streams.** A stream is detected by two requests to one 4 KB page whose line offsets move in one direction; from then
  on each request in that direction prefetches up to two lines beyond the furthest already prefetched, no more than 20
  lines ahead of the request and never past the page.
- **Superqueue.** A demand L2 miss or a prefetch that fetches its line holds one superqueue entry until the line arrives;
  a prefetch is not issued while all 48 are held (the manual: with many outstanding requests the streamer prefetches less
  far ahead), and a request that misses the L2 waits until one is free. Requests reach the L2 out of order in time, so an
  entry is held from the cycle of the request that booked it until its line arrives, and a booking is never given up
  before that. The statistics `waitQ` and `waitQCyc` count the requests that waited and their cycles.
- **Timing.** A prefetch brings its line into the L2 (and, through the L2's own miss, the LLC). A request that finds the
  line still in flight waits for its estimated arrival; a request that finds it already there pays an L2 hit. The
  prefetch's own memory request is timed and replayed like a demand miss, and its DRAM traffic counts in the memory
  statistics and in power, but no core waits for it: in the contention model it starts with the request that triggered
  it and nothing depends on its end. The memory controller counts the prefetcher's reads as `pfrd` / `pfrdlat` (also
  included in `rd` / `rdlat`), and each prefetcher reports its requests, its useful and late prefetches and the streams
  it detected.
- **In the replayed memory.** A prefetch's request is not one its core waits for: it is not reconciled against the core.
  It holds one of the core's superqueue entries from its release to its completion; the replay releases it, and an access
  the core waits for, only while an entry is free. A request that found a prefetched line is settled against the arrival
  the replay measured. The core's stall on prefetches is the union of its waits, so per core, in the order the waits
  began, the growth of the union of the waits the measured arrivals give less that of the waits the core was charged goes
  to the core's balance (waits the core overlaps count once; a request that found its line already there waits if the
  measured arrival is later). A measured arrival is placed on the consumer's timeline: the prefetch left at its own
  time, so the corrections already settled for the waits the core began after the prefetch was issued come off it (they
  moved the core, not the prefetch). A core whose prefetches arrive late therefore issues its next ones late as well, and
  one whose waits shrink cannot run ahead of the lines it still needs.
- **Not modelled.** The L1D prefetchers (next-line and instruction-pointer stride), code fetches as streamer triggers,
  and prefetching to the LLC only when the L2 is busy (the manual gives no threshold). Golden Cove's own prefetcher
  enhancements are described only as "enhanced data prefetchers for increased memory parallelism"; the streamer's
  published figures are used.

`l2_streamer: false` removes the prefetchers; a processing element's out-of-order core has none.


### The host's caches

A host (system scope: `hosts[]`, and the host of a co-simulation run) has the caches of the same Golden Cove core, from the `host`
section of the cache record `params/cache/default.yaml`. A host with no `cache:` block has exactly this hierarchy (the run prints
it: `host caches (cache record, host core)`), and so does a run without a host node where it needs one. A size, associativity or
latency the configuration gives replaces the record's for that host and the rest comes from the record: a level given a size keeps
the record's associativity and load-to-use latency unless it also gives them. When the record's ways do not make a power-of-two
number of sets at the size given, the nearest associativity within a factor of two that does is built and the run says so (32 KB
L1D: 8-way instead of 12; 32768 KB L3: 16-way instead of 15); if none does, the run is refused with a message that names the size
and the sizes that fit. `scripts/check-host-cache-defaults.py` checks the cases against the record. A processing element's caches
are the record's `levels`.

**The L3 has three forms.** Omitted: the record's, one slice per core (below). An explicit total size, `l3_kb: 32768`: that size,
shared by all the cores, with the record's 15 ways (adapted as above) and 33 ns unless `l3_ways` or `l3_latency_ns` is given.
`l3: none` (or `l3_kb: 0`): no last-level cache, and only that is. The L2's misses then go to the memory path, whose host-path
adder keeps the published cache path (no L3 is timed); the power model prices no L3, so there is no L3 leakage or dynamic power,
and the uncore-load term, which is 0.31 W per MB of last-level cache, is 0 (the uncore floor, 18.5 W per socket, stays); the run
prints `L3: none`. Any other value of `l3` is refused. Load-to-use is what a load that hits at that
level measures, from its issue to its data.

| Level | Size | Ways | Load-to-use | Source |
|---|---|---|---|---|
| L1D | 48 KB | 12 | 5 cycles | Intel 64 and IA-32 Architectures Optimization Reference Manual 248966-050 (Golden Cove: 48 KB data cache; Table 2-9, first level 5 cycles); Chips and Cheese, "Going Armchair Quarterback on Golden Cove's Caches" (12-way) |
| L1I | 32 KB | 8 | the array time (CACTI) | Wikipedia, Golden Cove |
| L2 | 2 MB per core | 16 | 16 cycles | Intel manual (2 MB on server parts); Chips and Cheese, "Sapphire Rapids: Golden Cove Hits Servers" (2 MB, 16 cycles) |
| L3 | one 1.875 MB slice per core, shared, non-inclusive | 15 | 33 ns | Chips and Cheese, same article (1.875 MB per core slice, "around 33 ns", non-inclusive); Wikipedia, Sapphire Rapids; Intel, Hot Chips 29 (non-inclusive L3) |

The ways of the four levels are the CPUID leaf 4 values of the QEMU cache model for Sapphire Rapids (qemu commit 8d69fc21,
"i386/cpu: Introduce cache model for SapphireRapids"): 12, 8, 16 and 15. The line is 64 B.

The L3 scales with the cores the host models: an N-core host has N slices of 1.875 MB (1 core 1.875 MB, 4 cores 7.5 MB,
16 cores 30 MB), shared by all its cores, and N stops of the host fabric. The simulator's set count is a power of two, so a core
count that is not one builds the next power of two of slices (6 cores: 8 slices, 15 MB).

**The L3 is non-inclusive** (`l3_inclusion`; the record's `non-inclusive`), as the server L3 has been since Skylake-SP (Intel,
"The New Intel Xeon Scalable Processor (formerly Skylake-SP)", Hot Chips 29, 2017, the slide "Inclusive vs Non-Inclusive L3";
Chips and Cheese, "Sapphire Rapids: Golden Cove Hits Servers": "SPR's L3 is clearly non-inclusive"). The L2 is the primary
cache and the L3 an overflow cache, following the three points of that slide:

1. a line read from memory fills the requesting L2 only;
2. an L2 eviction, modified or unmodified, is written into the L3 (a dirty L3 victim that no L2 holds is written back to
   memory, a clean one is dropped);
3. a line one core reads while another core holds it is copied into the L3 as well. A line found in the L3 that no other core
   holds moves to the requesting L2, and a line requested for writing leaves the L3.

A snoop filter tracks every line the L2s hold: their holders, whether one holds it exclusively, and whether it is dirty. It
holds no data and never invalidates an L2 to make room (it is sized by what the L2s hold), so coherence across the cores is
exact (it is priced as its own array, [power.md](power.md)). A request for a line that only another core's L2 holds is
answered by that L2 (the L3's latency, then the other L2's).
A core can keep about its L2 plus the L3 on chip (2 MB + 1.875 MB at one core). `l3_inclusion: inclusive` builds the L3 as a
superset of the L2s instead: an L2 then holds at most what the L3 holds, which at 1.875 MB per core is less than the 2 MB L2,
so at one core the L3 adds nothing.

A latency is charged where it belongs. The L1D charges its own to every access (5 cycles), the L2 the part beyond the L1D
(11), the L3 the part beyond the L2 (33 ns at the host clock less 16 cycles). The L3's value already contains the on-die
network a line crosses, so the host fabric's mean round trip is taken out of it (the port takes the fabric's shortest round
trip out of every request, the cache the difference of the mean and the shortest): a load that hits the L3 measures 33 ns at
any number of cores. The idle host memory latency (the host-path adder of each memory technology) is reduced by the same
33 ns, the cache path the L3 now times. The simulator's L2 and L3 have no MSHR limit of their own; the lines a core has in
flight are limited by the L1D's fill buffers (the core's `l1d_fill_buffers`).

The power model prices the same arrays. CACTI builds only power-of-two associativities, so the 12-way and 15-way arrays are
priced as 16-way with the same capacity. The host L3 is priced as its slices (`system.hosts[].cache.l3_slicing`, by default
`per_core`): one slice per core, each one McPAT instance of the L3's size divided by the slice count. McPAT sums their
area, leakage and clock trees, each slice takes its share of the accesses, misses and directory writes, and the die (its
clock trunk, the host ring's links) holds all of them. `monolithic` prices the L3 as one array of one bank per slice; a
slice count or `l3_slice_kb` sets the slices directly ([yaml_reference.md](yaml_reference.md)). The organisation
changes power and area only, never the timing. Another cache above 64 MB (a processing element's) is priced the same way
as the cache record's 2 MB slices. The processing elements' caches, and a host whose configuration gives its own cache block,
keep CACTI's array time as their latency, which is far below a load-to-use (1 cycle for a 256 KB array at 22 nm and 2 GHz).

**Host presets.** `system.hosts[].preset` names a processor in `params/host/<name>.yaml`: its clock, its L3 size and its
caches in the record's `host` format, which replace the record's host core for that host (the configuration's keys still
win). `zen4-epyc-9684x` is an AMD EPYC 9684X core (Zen 4 with 3D V-Cache) at its 3.7 GHz boost clock: 32 KB 8-way L1D at
4 cycles, 32 KB 8-way L1I, 1 MB 8-way L2 at 14 cycles, the 96 MB L3 of its core complex at 14.6 ns load-to-use, filled by
the L2's evictions (non-inclusive). `sapphirerapids-w9-3575x` is an Intel Xeon w9-3575X core at its 2.2 GHz base clock
(turbo off) with the record's Golden Cove caches and a 96 MB L3 (the processor has 97.5 MB, which no power-of-two set
count builds). Both 96 MB L3s are built 12-way for the same reason, and the run says so. Each file gives the sources of
its values. The out-of-order core is the core record's for every host. With `os: linux` a preset also gives the
OS-mode TLB (Zen 4: a 72-entry fully associative first level and a 3072-entry 24-way second level; Sapphire
Rapids: 96 entries 6-way and 2048 entries 16-way) and the cost of user-mode IRET, XSAVE, XRSTOR and VERW, measured on
the processor (`system_mode` in the file).

The old host (32 KB 8-way L1D, 32 KB 4-way L1I, 256 KB 8-way L2, a 32 MB 16-way L3, CACTI's array times of 1, 1, 1 and 6 cycles
as latencies) is the cache block `l1d_kb: 32`, `l1d_ways: 8`, `l1d_latency_ns: 0.5`, `l1i_kb: 32`, `l1i_ways: 4`,
`l1i_latency_ns: 0.5`, `l2_kb: 256`, `l2_ways: 8`, `l2_latency_ns: 0.5`, `l3_kb: 32768`, `l3_ways: 16`, `l3_latency_ns: 3.0`,
`l3_inclusion: inclusive`.

## Notes

- `null_core` issues no memory or network traffic -- its load/store handlers are
  empty, so it drops every access. It therefore cannot drive memory- or
  network-only studies (use `alu_core` with `access_factor`/`compute_factor`).
  Its role today is an IPC = 1 control/upper-bound baseline. Note: PIMID does not
  switch core models mid-run, so `null_core` cannot yet fast-forward non-ROI
  regions into a detailed core; true fast-forward (a mid-run core switch, a
  separate mechanism from trace/replay) is not supported.
- In-order/out-of-order cores automatically upgrade a `simple` memory controller to
  `weavesimple` for correct weave-phase interaction.
- `in_order_core` reuses the same in-tree x86 decoder as `ooo_core` (below) to
  drive an in-order scoreboard: per-register ready-cycle tracking, dual-issue in
  program order, functional-unit port contention, and load-use stalls (no
  reordering). The scoreboard carries across basic-block boundaries and drains
  only at mispredict flushes and scheduler boundaries
  (join/phase/context-switch). Branch modeling (`branch_predictor: pag`, the
  default; `none` is described above) matches `ooo_core`: a 2-level PAg
  predictor for conditional direction plus a 512-entry BTB (indirect jmp/call
  targets) and 16-entry return-address stack, all fed with real outcomes. A
  conditional mispredict and an indirect jmp/call or return target miss charge
  the execute-depth flush bubble (the target is known only at execute); a taken
  direct branch (jcc, call rel) that misses the BTB charges the shorter
  decode-depth resteer bubble (1.11.98; 7 and 4 cycles
  from the core record `params/core/default.yaml`, set per run with
  `core.in_order.mispredict_penalty_cycles` / `core.in_order.resteer_penalty_cycles`;
  env overrides `PIMID_INORDER_MISPRED_PENALTY` / `PIMID_INORDER_RESTEER_PENALTY`;
  disable all branch modeling with `PIMID_INORDER_NOBRANCH=1`). (1.11.44: the legacy IPC = 1
  `PIMID_INORDER_NODECODE` escape hatch is removed -- its A/B purpose ended
  with the 1.4.x validation, and release-vs-release builds are the baseline
  method. The in-order core has exactly one timing model.) The issue width is configurable via `pim.pe.issue_width`
  (default 2, valid 1-6 -- the core's six issue ports; any other width is
  refused since 1.12.2, where it used to run at 2; env `PIMID_INORDER_WIDTH`
  overrides YAML). Diagnostics per
  in-order core: `uops`, `decodedBbls`, `syntheticBbls`, `depStalls`,
  `issueStalls`, `branches`, `takenBranches` (1.12.1), `mispredBranches`,
  `mispredStallCycles`, `indirBranches`, `indirMispreds`, `rasReturns`,
  `rasMispreds`, `directBranches`, `btbMisses`, `roiBpHistWrites`,
  `roiBpPhtWrites`, `repDrainedLoads/Stores`, `memMismatchLoads/Stores`.
- In either mode the plugin decodes each guest x86 instruction
  into ZSim `DynUop`s (register read/write sets, latency class, functional-unit
  port, load/store markers) with a minimal in-tree x86-64 decoder
  (`external/zsim/src/x86_decoder.h`). This drives the out-of-order core's
  dependency-driven pipeline (the core record's window: a 128-entry ROB on a
  processing element, 512 entries on a host core; 4-wide issue, port contention,
  load/store queues, register scoreboard) instead of the old synthetic 1-CPI
  path, so `ooo_core` now models ILP and memory-level parallelism: on
  compute-bound kernels it retires faster than `in_order_core` (typical gaps
  2-3.5x under HBM3/16-PE/detailed-NoC; the gap tracks the kernel's ILP/MLP).
  The decoder covers the common
  integer/SSE/SSE2/AVX forms precisely (full integer ALU incl. group-1 immediate
  arithmetic and shifts, load-op/rmw, lea, push/pop/call/ret, mov-imm,
  movzx/movsx/movsxd, jcc/cmov/setcc, SSE/SSE2 scalar+packed FP add/mul/div/sqrt/
  cvt/compare, packed-integer logic/add/sub/mul/shift/shuffle/pack, pmovmskb,
  bsf/bsr, BMI2 bzhi/pdep/pext, vpbroadcast, lock-prefixed atomics/cmpxchg/xadd/
  xchg as fenced rmw, div/idiv with the true rdx:rax pair via a merge uop +
  divide uop, and widening mul rd={rax,rdx}). (1.14.17) Every micro-op
  carries a profile class in `DynUop::pad`; the executing core replaces the
  inline latency, port mask and occupancy with its own table
  (`params/isa/x86_64.yaml`: Golden Cove out-of-order, Skymont in-order).
  The decoder marks a load+op's execution half and a macro-fused Jcc, and
  the core applies a mark only when its profile states the rule. The
  instruction forms that get their own class are integer shifts/rotates
  (`SHIFT`), vector shifts (`VECSHIFT`), packed-integer multiply
  (`VECMUL`), `movd`/`movq` between a GPR and an XMM register (`XGMOV`) and
  conditional moves (`CMOV`). A plain register move (`MOV`) is separate
  from the other move forms: Golden Cove eliminates it at rename (latency
  0), while a fetched immediate, movzx/movsx, movsxd, setcc and xchg stay
  ALU operations. rep movs/stos use a documented
  block-copy model: register-side dependency uops plus the QEMU-delivered
  accesses through a drain after the block's last uop, counted as
  `repDrainedLoads/Stores`. ((1.12.279)) Every core type receives a REP string
  instruction's accesses once per line: within one instruction, an access to
  the line its previous access of the same kind touched is not delivered
  again, so a byte-wise `rep movsb` (glibc's copy above 2112 B) costs about
  one access per line, as the vector copy below the threshold does. The drain is serial only on `in_order_core` (each
  access waits for the previous response); on `ooo_core` they
  cost no issue cycles, and each one holds what any other load or store holds
  (since 1.14.71): it goes when a load-queue or store-queue entry and a
  reorder-buffer entry are free, keeps them until its line has arrived or is
  written, and a line that comes from beyond the L1D holds a fill buffer. A
  mispredicted terminator of that block redirects from the last one's
  completion. Before 1.14.71 these accesses held nothing in user mode, so the
  core did not wait for the memory during a large copy; `core.ooo.rep_strings_held: 0`
  gives that rule. Full-system runs have a rule of their own
  (`os_config.rep_strings`). The
  generic-uop fallback is ~0.0% of dynamic instructions (only serializing ops:
  syscall/cpuid/rdtsc/xsave). Unrecognized instructions' memory accesses are
  absorbed by a tolerant load/store drain, so counts never desync (measured
  memMismatch is <0.05% of memory ops). Branch modeling: the direction predictor
  is driven by the real per-branch direction (resolved from the actual next TB),
  and indirect jmp/call targets and returns are predicted by a 512-entry
  direct-mapped BTB (last-seen-target) plus a 16-entry return-address stack --
  wrong targets pay the same front-end redirect as a conditional mispredict.
  The redirect is resolution-bound and its total cost is the core record's
  `ooo.mispredict_penalty_cycles` (17 cycles, Westmere-class; set per run
  with `core.ooo.mispredict_penalty_cycles`, at least 9): fetch restarts
  after the mispredicted branch uop completes (execute-complete, not ROB
  retirement), placed so that the first correct-path uop dispatches no
  earlier than the branch's resolution + the penalty. The pipeline's stage
  model already charges 9 of those cycles after any fetch restart
  (fetch->decode 3 + issue->dispatch 6), so the restart itself is placed
  penalty - 9 = 8 cycles after resolution; through 1.11.x the restart was at
  resolution and a mispredict cost those 9 cycles alone (1.12.0). An L1I
  miss on the correct path adds its latency on top. The same value sizes the
  wrong-path fetch (Model boundaries, above).
  Diagnostics per out-of-order core:
  `uops`, `decodedBbls`, `syntheticBbls`, `approxInstrs`, `mispredBranches`,
  `indirBranches`, `indirMispreds`, `rasReturns`, `rasMispreds`,
  `repDrainedLoads/Stores`,
  `memMismatchLoads/Stores`. Env toggles: `PIMID_OOO_NODECODE=1` forces the legacy
  synthetic path; `PIMID_OOO_NOBRANCH=1` disables all branch modeling (direction, BTB, RAS);
  `PIMID_OOO_DUMP=1` profiles which opcodes hit the generic fallback (weighted by
  dynamic count); `PIMID_OOO_DEBUG=1` traces the first decoded BBLs. Other core
  types ignore the decoded uops and never receive branch callbacks, so their
  timing is byte-for-byte unchanged.
