# PIM Kernels Makefile -- builds 8 benchmarks x 3 variants (serial, OpenMP, MPI)
# All .c files compiled as C++ (g++) for zsim_hooks.h compatibility.
#
# Cross-built guests (scripts/build_guest_isa.sh) set ISA, CXX, MPICXX, OUT,
# SUBDIR and the MPI header/link flags; the defaults build the native x86-64
# binaries in place, exactly as before.

BENCHDIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
ZSIM_HOOKS := $(BENCHDIR)/../../external/zsim/misc/hooks
# (1.14.14) every kernel includes these; make must rebuild when a hook or the
# scratchpad interface changes, not only when a .c does.
KERNEL_HDRS := $(ZSIM_HOOKS)/zsim_hooks.h $(BENCHDIR)../include/pimid_spm.h

ISA      ?= x86
CXX      ?= g++
MPICXX   ?= mpicxx
# Where the binaries go (<OUT><kernel>[/<SUBDIR>]/<binary>). The default is the
# source directory (its trailing slash is part of BENCHDIR). The native build
# and the one-directory cross build leave SUBDIR empty; the in-tree cross build
# sets SUBDIR=rv64, so a kernel's cross-built binaries sit beside its native
# ones (1.14.14).
OUT      ?= $(BENCHDIR)
SUBDIR   ?=
SUBDIRARG = $(if $(SUBDIR),/$(SUBDIR),)
CXXFLAGS := -std=c++11 -O2 -Wall -I$(ZSIM_HOOKS) -I$(BENCHDIR)../include
OMPFLAGS := -fopenmp
# 1.12.18 (bind at load): every symbol is bound before main
# (no lazy-binding resolution inside the ROI); the simulator also sets
# LD_BIND_NOW=1 for the guest.
LDFLAGS  := -Wl,-z,now -lpthread
# MPI compile/link extras: empty for the native build (mpicxx carries them), the
# cross build passes its own mpi.h directory and shim (scripts/build_guest_isa.sh).
MPI_INC     ?=
MPI_LDFLAGS ?=

KERNELS := stream_triad vector_add gemv spmv_csr bfs histogram reduction stencil_2d pointer_chase
# Targets per kernel
SERIAL_BINS := $(foreach k,$(KERNELS),$(OUT)$(k)$(SUBDIRARG)/$(k))
OMP_BINS    := $(foreach k,$(KERNELS),$(OUT)$(k)$(SUBDIRARG)/$(k)_omp)
MPI_BINS    := $(foreach k,$(KERNELS),$(OUT)$(k)$(SUBDIRARG)/$(k)_mpi)

# Check if mpicxx is available. `which $(MPICXX) && echo yes || echo no`
# captured by $(shell) yields "/usr/bin/mpicxx\nyes" (since $(shell) collects
# combined stdout), so $(HAS_MPI) was never literally "yes" and MPI builds
# silently never ran. Use command -v with stdout-suppressed so only the
# yes/no signal is captured.
HAS_MPI := $(shell command -v $(MPICXX) >/dev/null 2>&1 && echo yes || echo no)

.PHONY: all clean serial omp mpi

all: serial omp pum cppk
ifeq ($(HAS_MPI),yes)
all: mpi
else
	@echo "NOTE: mpicxx not found, skipping MPI variants"
endif

serial: $(SERIAL_BINS)
omp: $(OMP_BINS)
mpi: $(MPI_BINS)

# Serial: <kernel>/<kernel>.c -> <kernel>/<kernel>
define SERIAL_RULE
$(OUT)$(1)$(SUBDIRARG)/$(1): $(BENCHDIR)$(1)/$(1).c $(KERNEL_HDRS)
	@mkdir -p $(OUT)$(1)$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $$@ $$<
endef
$(foreach k,$(KERNELS),$(eval $(call SERIAL_RULE,$(k))))

# OpenMP: <kernel>/<kernel>_omp.c -> <kernel>/<kernel>_omp
define OMP_RULE
$(OUT)$(1)$(SUBDIRARG)/$(1)_omp: $(BENCHDIR)$(1)/$(1)_omp.c $(KERNEL_HDRS)
	@mkdir -p $(OUT)$(1)$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(OMPFLAGS) $(LDFLAGS) -o $$@ $$<
endef
$(foreach k,$(KERNELS),$(eval $(call OMP_RULE,$(k))))

# MPI: <kernel>/<kernel>_mpi.c -> <kernel>/<kernel>_mpi
define MPI_RULE
$(OUT)$(1)$(SUBDIRARG)/$(1)_mpi: $(BENCHDIR)$(1)/$(1)_mpi.c $(KERNEL_HDRS)
	@mkdir -p $(OUT)$(1)$(SUBDIRARG)
	$(MPICXX) $(CXXFLAGS) $(MPI_INC) $(LDFLAGS) -o $$@ $$< $(MPI_LDFLAGS)
endef
$(foreach k,$(KERNELS),$(eval $(call MPI_RULE,$(k))))

# (1.13.2) the one-copy transport microbenchmarks (MPI only)
MICRO_BINS := $(OUT)mpi_micro$(SUBDIRARG)/mpi_micro_mpi
mpi: $(MICRO_BINS)
$(OUT)mpi_micro$(SUBDIRARG)/mpi_micro_mpi: $(BENCHDIR)mpi_micro/mpi_micro_mpi.c $(KERNEL_HDRS)
	@mkdir -p $(OUT)mpi_micro$(SUBDIRARG)
	$(MPICXX) $(CXXFLAGS) $(MPI_INC) $(LDFLAGS) -o $@ $< $(MPI_LDFLAGS)

# (1.14.19) the PuM variants: the integer baselines, the API kernels and the
# per-operation microbenchmark.  The sources include pimid_pum.h, which is
# header-only, so they build with the same flags as every other kernel.
PUM_BINS := $(OUT)vector_add$(SUBDIRARG)/vector_add_i32 \
            $(OUT)vector_add$(SUBDIRARG)/vector_add_i32_pum \
            $(OUT)stream_triad$(SUBDIRARG)/stream_triad_i32 \
            $(OUT)stream_triad$(SUBDIRARG)/stream_triad_i32_pum \
            $(OUT)bfs$(SUBDIRARG)/bfs_pum \
            $(OUT)pum_micro$(SUBDIRARG)/pum_micro \
            $(OUT)pum_micro$(SUBDIRARG)/pum_micro_scalar

pum: $(PUM_BINS)

$(OUT)vector_add$(SUBDIRARG)/vector_add_i32: $(BENCHDIR)vector_add/vector_add_i32.c $(KERNEL_HDRS)
	@mkdir -p $(OUT)vector_add$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $<
$(OUT)vector_add$(SUBDIRARG)/vector_add_i32_pum: $(BENCHDIR)vector_add/vector_add_i32_pum.c $(KERNEL_HDRS) $(BENCHDIR)../include/pimid_pum.h
	@mkdir -p $(OUT)vector_add$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $<
$(OUT)stream_triad$(SUBDIRARG)/stream_triad_i32: $(BENCHDIR)stream_triad/stream_triad_i32.c $(KERNEL_HDRS)
	@mkdir -p $(OUT)stream_triad$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $<
$(OUT)stream_triad$(SUBDIRARG)/stream_triad_i32_pum: $(BENCHDIR)stream_triad/stream_triad_i32_pum.c $(KERNEL_HDRS) $(BENCHDIR)../include/pimid_pum.h
	@mkdir -p $(OUT)stream_triad$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $<
$(OUT)bfs$(SUBDIRARG)/bfs_pum: $(BENCHDIR)bfs/bfs_pum.c $(KERNEL_HDRS) $(BENCHDIR)../include/pimid_pum.h
	@mkdir -p $(OUT)bfs$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $<
$(OUT)pum_micro$(SUBDIRARG)/pum_micro: $(BENCHDIR)pum_micro/pum_micro.c $(KERNEL_HDRS) $(BENCHDIR)../include/pimid_pum.h
	@mkdir -p $(OUT)pum_micro$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $<
# (1.14.21) the scalar twin of pum_micro: the unmodified kernel the PuM inference detector is checked against
$(OUT)pum_micro$(SUBDIRARG)/pum_micro_scalar: $(BENCHDIR)pum_micro/pum_micro_scalar.c $(KERNEL_HDRS)
	@mkdir -p $(OUT)pum_micro$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $<

# (1.14.19) the multi-PE PuM kernels: an OpenMP variant per kernel
# (one PuM operation per thread on that PE) and an MPI variant per rank.
PUM_OMP_BINS := $(OUT)vector_add$(SUBDIRARG)/vector_add_i32_pum_omp \
                $(OUT)stream_triad$(SUBDIRARG)/stream_triad_i32_pum_omp \
                $(OUT)vector_add$(SUBDIRARG)/vector_add_i32_omp \
                $(OUT)stream_triad$(SUBDIRARG)/stream_triad_i32_omp
PUM_MPI_BINS := $(OUT)vector_add$(SUBDIRARG)/vector_add_i32_pum_mpi
omp: $(PUM_OMP_BINS)
mpi: $(PUM_MPI_BINS)
$(OUT)vector_add$(SUBDIRARG)/vector_add_i32_pum_omp: $(BENCHDIR)vector_add/vector_add_i32_pum_omp.c $(KERNEL_HDRS) $(BENCHDIR)../include/pimid_pum.h
	@mkdir -p $(OUT)vector_add$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(OMPFLAGS) $(LDFLAGS) -o $@ $<
$(OUT)stream_triad$(SUBDIRARG)/stream_triad_i32_pum_omp: $(BENCHDIR)stream_triad/stream_triad_i32_pum_omp.c $(KERNEL_HDRS) $(BENCHDIR)../include/pimid_pum.h
	@mkdir -p $(OUT)stream_triad$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(OMPFLAGS) $(LDFLAGS) -o $@ $<
# (1.14.21) the scalar OpenMP twins of the two PuM OpenMP kernels (the unmodified kernels pim.pe.pum.infer is checked against)
$(OUT)vector_add$(SUBDIRARG)/vector_add_i32_omp: $(BENCHDIR)vector_add/vector_add_i32_omp.c $(KERNEL_HDRS)
	@mkdir -p $(OUT)vector_add$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(OMPFLAGS) $(LDFLAGS) -o $@ $<
$(OUT)stream_triad$(SUBDIRARG)/stream_triad_i32_omp: $(BENCHDIR)stream_triad/stream_triad_i32_omp.c $(KERNEL_HDRS)
	@mkdir -p $(OUT)stream_triad$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(OMPFLAGS) $(LDFLAGS) -o $@ $<
$(OUT)vector_add$(SUBDIRARG)/vector_add_i32_pum_mpi: $(BENCHDIR)vector_add/vector_add_i32_pum_mpi.c $(KERNEL_HDRS) $(BENCHDIR)../include/pimid_pum.h
	@mkdir -p $(OUT)vector_add$(SUBDIRARG)
	$(MPICXX) $(CXXFLAGS) $(MPI_INC) $(LDFLAGS) -o $@ $< $(MPI_LDFLAGS)

# (1.14.21) the C++ kernels (std::unordered_map, std::list): hash_map and linked_list, each serial and OpenMP, with
# several kinds of access (iterate or lookup; sequential or random order). `make cppk` builds them.
CPP_KERNELS := hash_map linked_list
CPP_BINS := $(foreach k,$(CPP_KERNELS),$(OUT)$(k)$(SUBDIRARG)/$(k) $(OUT)$(k)$(SUBDIRARG)/$(k)_omp)
.PHONY: cppk

# (1.14.24) the shared-bus microbenchmark of the bus check (scripts/README_bus_summary.md): C++17, x86-64 guest
BUSMB_BIN := $(OUT)bus_mb$(SUBDIRARG)/bus_mb
.PHONY: busmb
busmb: $(BUSMB_BIN)
$(BUSMB_BIN): $(BENCHDIR)bus_mb/bus_mb.cpp $(KERNEL_HDRS)
	@mkdir -p $(OUT)bus_mb$(SUBDIRARG)
	$(CXX) $(subst -std=c++11,-std=c++17,$(CXXFLAGS)) -o $@ $< $(LDFLAGS)
cppk: $(CPP_BINS)
define CPP_RULE
$(OUT)$(1)$(SUBDIRARG)/$(1): $(BENCHDIR)$(1)/$(1).cpp $(KERNEL_HDRS)
	@mkdir -p $(OUT)$(1)$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $$@ $$<
$(OUT)$(1)$(SUBDIRARG)/$(1)_omp: $(BENCHDIR)$(1)/$(1)_omp.cpp $(KERNEL_HDRS)
	@mkdir -p $(OUT)$(1)$(SUBDIRARG)
	$(CXX) $(CXXFLAGS) $(OMPFLAGS) $(LDFLAGS) -o $$@ $$<
endef
$(foreach k,$(CPP_KERNELS),$(eval $(call CPP_RULE,$(k))))
# `make clean` removes these binaries too: they join MICRO_BINS, which the clean rule's file list names.
MICRO_BINS += $(CPP_BINS)

clean:
	rm -f $(SERIAL_BINS) $(OMP_BINS) $(MPI_BINS) $(MICRO_BINS) $(PUM_BINS) $(PUM_OMP_BINS) $(PUM_MPI_BINS)
