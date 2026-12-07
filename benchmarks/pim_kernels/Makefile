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
CXXFLAGS := -std=c++11 -O2 -Wall -I$(ZSIM_HOOKS)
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

all: serial omp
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

clean:
	rm -f $(SERIAL_BINS) $(OMP_BINS) $(MPI_BINS) $(MICRO_BINS)
