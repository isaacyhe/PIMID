//===- plugins-nextgen/pimid/src/rtl.cpp - PIMID PE device plugin -*- C++ -*-===//
//
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
// Derived from LLVM's generic ELF 64-bit host plugin (offload/plugins-nextgen/
// host/src/rtl.cpp, part of the LLVM Project, under the Apache License v2.0
// with LLVM Exceptions). It links libpimid (GPL-2.0), which the LLVM exception
// permits.
//
//===----------------------------------------------------------------------===//
//
// The OpenMP offload plugin of PIMID's PE device in a Linux guest (OS mode).
//
// The PEs run x86-64 code in the caller's address space, through its page
// table, so a target image is ordinary x86-64 code (clang's
// -fopenmp-targets=x86_64-pc-linux-gnu) and the image is loaded into the
// process with dlopen, as the host plugin loads it. A kernel then runs on the
// PEs of a /dev/pimid0 context (libpimid): every PE starts at the PE runtime's
// __pimid_omp_pe_main, which the image must contain (link it with
// pimid_omp_pe.o), with a launch record that names the kernel and its
// arguments. Teams and threads map onto PEs (see pimid_omp_pe.c).
//
// Mapped data (PIMID_TARGET_MAP):
//   shared (default)  the PEs use the host's memory where it is: a map clause
//                     neither allocates nor copies (libomptarget's zero-copy
//                     mapping); the launch pins the mapped sections, faulting
//                     in pages that are not present yet;
//   device            a map clause allocates on the device's memory node
//                     (pimid_alloc: the first memory node without CPUs, or
//                     ordinary memory when the guest has none) and copies.
//
// Other variables: PIMID_TARGET_PES (the context's PEs; default every free
// PE), PIMID_TARGET_QUIET=1 (no line at device start), PIMID_TARGET_TRACE=1
// (a line per device start, image load, allocation, copy and launch on the
// guest console).
//
// Without /dev/pimid0 the plugin reports no device, and target regions run on
// the host (OpenMP's host fallback).
//
//===----------------------------------------------------------------------===//

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>

#include "Shared/Debug.h"
#include "Shared/Environment.h"
#include "Utils/ELF.h"

#include "GlobalHandler.h"
#include "OpenMP/OMPT/Callback.h"
#include "PluginInterface.h"
#include "omptarget.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/Frontend/OpenMP/OMPConstants.h"
#include "llvm/Frontend/OpenMP/OMPDeviceConstants.h"
#include "llvm/Frontend/OpenMP/OMPGridValues.h"

extern "C" {
#include "libpimid.h"
#include "pimid.h"
#include "pimid_omp_pe.h"
}

// after LLVM's headers: <link.h> brings <elf.h>, whose macros name LLVM's ELF enumerators
#include <link.h>

namespace llvm {
namespace omp {
namespace target {
namespace plugin {

struct PimidKernelTy;
struct PimidDeviceTy;
struct PimidPluginTy;

/// What a PE records before ending a launch on a call it does not run.
static const char *peErrorName(uint32_t Code) {
  static const char *const Names[PIMID_OMP_ERR_COUNT] = {
      "an unexpected start",
      "an explicit task",
      "an ordered region",
      "a doacross loop",
      "copyprivate",
      "an OpenMP memory allocator",
      "a threadprivate variable",
      "omp_get_wtime or omp_get_wtick",
      "a teams or parallel region with more than 64 arguments",
      "serialized parallel regions nested too deep",
      "an OpenMP lock routine",
  };
  return Code < PIMID_OMP_ERR_COUNT ? Names[Code] : "an unknown call";
}

/// PIMID_TARGET_TRACE=1: one line per device start, image load, allocation,
/// copy and launch on the guest console (/dev/console), which a run keeps
/// even when the program does not end.
static void trace(const char *Fmt, ...) __attribute__((format(printf, 1, 2)));
static void trace(const char *Fmt, ...) {
  static int Fd = -2;
  if (Fd == -2) {
    const char *T = getenv("PIMID_TARGET_TRACE");
    Fd = (T && *T && strcmp(T, "0")) ? open("/dev/console", O_WRONLY | O_CLOEXEC)
                                     : -1;
  }
  if (Fd < 0)
    return;
  char Buf[512];
  va_list Ap;
  va_start(Ap, Fmt);
  int N = vsnprintf(Buf, sizeof(Buf) - 1, Fmt, Ap);
  va_end(Ap);
  if (N < 0)
    return;
  if (N > (int)sizeof(Buf) - 2)
    N = sizeof(Buf) - 2;
  Buf[N++] = '\n';
  ssize_t W = write(Fd, Buf, N);
  (void)W;
}

/// A loaded target image: the dlopen handle, the PE entry and the runtime's
/// pointer to the launch record.
struct PimidDeviceImageTy : public DeviceImageTy {
  PimidDeviceImageTy(int32_t ImageId, GenericDeviceTy &Device,
                     const __tgt_device_image *TgtImage)
      : DeviceImageTy(ImageId, Device, TgtImage) {}

  void *Handle = nullptr;
  void (*PeMain)(void *) = nullptr;
  void **LaunchPtr = nullptr;
};

/// A kernel: the outlined target region's address in the loaded image.
struct PimidKernelTy : public GenericKernelTy {
  PimidKernelTy(const char *Name) : GenericKernelTy(Name) {}

  Error initImpl(GenericDeviceTy &Device, DeviceImageTy &Image) override {
    PimidDeviceImageTy &Img = static_cast<PimidDeviceImageTy &>(Image);
    Func = dlsym(Img.Handle, getName());
    if (!Func)
      return Plugin::error("Invalid function for kernel %s", getName());
    KernelEnvironment.Configuration.ExecMode = OMP_TGT_EXEC_MODE_GENERIC;
    KernelEnvironment.Configuration.MayUseNestedParallelism = /*Unknown=*/2;
    KernelEnvironment.Configuration.UseGenericStateMachine = /*Unknown=*/2;
    // The generic layer's thread count is not used: the PE runtime places
    // teams and threads on the context's PEs.
    MaxNumThreads = 1;
    return Plugin::success();
  }

  Error launchImpl(GenericDeviceTy &GenericDevice, uint32_t NumThreads[3],
                   uint32_t NumBlocks[3], KernelArgsTy &KernelArgs,
                   KernelLaunchParamsTy LaunchParams,
                   AsyncInfoWrapperTy &AsyncInfoWrapper) const override;

  void *Func = nullptr;
};

/// The device: one /dev/pimid0 context and the launch block of the PE
/// runtime.
struct PimidDeviceTy : public GenericDeviceTy {
  PimidDeviceTy(GenericPluginTy &Plugin, int32_t DeviceId, int32_t NumDevices)
      : GenericDeviceTy(Plugin, DeviceId, NumDevices, PimidGridValues) {}

  ~PimidDeviceTy() {}

  Error initImpl(GenericPluginTy &Plugin) override {
    const char *Pes = getenv("PIMID_TARGET_PES");
    const char *Map = getenv("PIMID_TARGET_MAP");
    unsigned Want = Pes ? (unsigned)strtoul(Pes, nullptr, 10) : 0;

    if (Map && *Map) {
      if (!strcmp(Map, "device"))
        CopyMode = true;
      else if (strcmp(Map, "shared"))
        return Plugin::error("PIMID_TARGET_MAP=%s: use shared or device", Map);
    }
    Dev = pimid_open(Want);
    if (!Dev)
      return Plugin::error("/dev/pimid0: no context with %u PEs: %s", Want,
                           strerror(errno));
    pimid_query(Dev, &Info);
    NumPes = Info.ctx_pes;
    BlockBytes = PIMID_OMP_BLOCK_BYTES(NumPes);
    Block = static_cast<char *>(pimid_alloc(Dev, BlockBytes));
    if (!Block)
      return Plugin::error("the PE runtime's launch block: %s",
                           strerror(errno));
    // The instructions a PE runs in this library: its start and its end
    // (libpimid's pimid_pe_entry and pimid_pe_exit, around pimid_launch).
    uintptr_t Base, Stride;
    pimid_pe_stacks(Dev, &Base, &Stride);
    StkBase = Base;
    StkStride = Stride;
    pimid_pin_code(Dev);
    trace("[pimid] device: %u of %u PEs, stacks 0x%llx stride %llu, block %p "
          "(%zu bytes), mapping %s",
          Info.ctx_pes, Info.num_pes, (unsigned long long)StkBase,
          (unsigned long long)StkStride, (void *)Block, BlockBytes,
          CopyMode ? "device" : "shared");
    if (!getenv("PIMID_TARGET_QUIET") || !*getenv("PIMID_TARGET_QUIET"))
      fprintf(stderr,
              "[pimid] OpenMP target device: %u of %u PEs; mapped data %s\n",
              Info.ctx_pes, Info.num_pes,
              CopyMode ? (Info.alloc_node >= 0
                              ? "copied to device memory (a node without CPUs)"
                              : "copied (no memory node without CPUs: "
                                "ordinary memory)")
                       : "shared with the host (no copies)");
    return Plugin::success();
  }

  Error deinitImpl() override {
    if (Dev) {
      pimid_close(Dev);
      Dev = nullptr;
    }
    return Plugin::success();
  }

  std::string getComputeUnitKind() const override { return "pimid-pe"; }

  Expected<GenericKernelTy &> constructKernel(const char *Name) override {
    PimidKernelTy *K = Plugin.allocate<PimidKernelTy>();
    if (!K)
      return Plugin::error("Failed to allocate memory for a kernel");
    new (K) PimidKernelTy(Name);
    return *K;
  }

  Error setContext() override { return Plugin::success(); }

  /// The image's loaded segments: every launch pins them (the writable parts
  /// writable, outside RELRO), so the PEs find them present.
  struct SegCtx {
    const char *Name;
    PimidDeviceTy *Dev;
    int Found;
  };

  static int pinSegments(struct dl_phdr_info *I, size_t, void *Data) {
    SegCtx *C = static_cast<SegCtx *>(Data);
    uintptr_t RelroA = 0, RelroB = 0;

    if (!I->dlpi_name || strcmp(I->dlpi_name, C->Name))
      return 0;
    C->Found = 1;
    for (int K = 0; K < I->dlpi_phnum; K++)
      if (I->dlpi_phdr[K].p_type == PT_GNU_RELRO) {
        RelroA = I->dlpi_addr + I->dlpi_phdr[K].p_vaddr;
        RelroB = RelroA + I->dlpi_phdr[K].p_memsz;
        RelroA &= ~(uintptr_t)4095;
        RelroB &= ~(uintptr_t)4095; // the kernel protects whole pages only
      }
    for (int K = 0; K < I->dlpi_phnum; K++) {
      const ElfW(Phdr) &P = I->dlpi_phdr[K];
      if (P.p_type != PT_LOAD || !P.p_memsz)
        continue;
      uintptr_t A = (I->dlpi_addr + P.p_vaddr) & ~(uintptr_t)4095;
      uintptr_t B = (I->dlpi_addr + P.p_vaddr + P.p_memsz + 4095) &
                    ~(uintptr_t)4095;
      if (!(P.p_flags & PF_W)) {
        pimid_pin(C->Dev->Dev, (void *)A, B - A, 0);
        continue;
      }
      if (RelroB > RelroA && RelroA < B && RelroB > A) {
        uintptr_t RA = RelroA > A ? RelroA : A, RB = RelroB < B ? RelroB : B;
        if (RA > A)
          pimid_pin(C->Dev->Dev, (void *)A, RA - A, 1);
        pimid_pin(C->Dev->Dev, (void *)RA, RB - RA, 0);
        A = RB;
      }
      if (B > A)
        pimid_pin(C->Dev->Dev, (void *)A, B - A, 1);
    }
    return 1;
  }

  Expected<DeviceImageTy *> loadBinaryImpl(const __tgt_device_image *TgtImage,
                                           int32_t ImageId) override {
    PimidDeviceImageTy *Image = Plugin.allocate<PimidDeviceImageTy>();
    new (Image) PimidDeviceImageTy(ImageId, *this, TgtImage);

    char TmpFileName[] = "/tmp/pimid_target_XXXXXX";
    int Fd = mkstemp(TmpFileName);
    if (Fd == -1)
      return Plugin::error("Failed to create a file for the target image");
    FILE *F = fdopen(Fd, "wb");
    if (!F)
      return Plugin::error("Failed to open %s for the target image",
                           TmpFileName);
    if (fwrite(Image->getStart(), Image->getSize(), 1, F) != 1) {
      fclose(F);
      return Plugin::error("Failed to write the target image to %s",
                           TmpFileName);
    }
    if (fclose(F))
      return Plugin::error("Failed to close %s with the target image",
                           TmpFileName);
    Image->Handle = dlopen(TmpFileName, RTLD_NOW | RTLD_LOCAL);
    if (!Image->Handle) {
      const char *E = dlerror();
      unlink(TmpFileName);
      return Plugin::error("Failed to load the target image: %s",
                           E ? E : "dlopen failed");
    }
    Image->PeMain =
        reinterpret_cast<void (*)(void *)>(dlsym(Image->Handle,
                                                 "__pimid_omp_pe_main"));
    Image->LaunchPtr =
        static_cast<void **>(dlsym(Image->Handle, "__pimid_omp_launch_ptr"));
    if (!Image->PeMain || !Image->LaunchPtr) {
      unlink(TmpFileName);
      return Plugin::error(
          "the target image has no PE runtime: link it with pimid_omp_pe.o "
          "(-Xoffload-linker-x86_64-pc-linux-gnu .../pimid_omp_pe.o)");
    }
    SegCtx C = {TmpFileName, this, 0};
    dl_iterate_phdr(pinSegments, &C);
    unlink(TmpFileName); // the mapping stays
    if (!C.Found)
      return Plugin::error("the target image's segments were not found");
    *Image->LaunchPtr = Block;
    trace("[pimid] image %d loaded (%zu bytes), PE entry %p", ImageId,
          (size_t)Image->getSize(), (void *)Image->PeMain);
    return Image;
  }

  /// Device memory: pimid_alloc (the device's memory node; pinned at every
  /// launch).
  void *allocate(size_t Size, void *, TargetAllocTy Kind) override {
    if (Size == 0)
      return nullptr;
    switch (Kind) {
    case TARGET_ALLOC_DEFAULT:
    case TARGET_ALLOC_DEVICE:
    case TARGET_ALLOC_HOST:
    case TARGET_ALLOC_SHARED:
    case TARGET_ALLOC_DEVICE_NON_BLOCKING:
      break;
    }
    std::lock_guard<std::mutex> G(Mtx);
    void *P = pimid_alloc(Dev, Size);
    trace("[pimid] allocate %zu bytes (kind %d): %p", Size, (int)Kind, P);
    return P;
  }

  int free(void *TgtPtr, TargetAllocTy Kind) override {
    std::lock_guard<std::mutex> G(Mtx);
    trace("[pimid] free %p", TgtPtr);
    if (TgtPtr && pimid_dealloc(Dev, TgtPtr))
      return OFFLOAD_FAIL;
    return OFFLOAD_SUCCESS;
  }

  Expected<void *> dataLockImpl(void *HstPtr, int64_t Size) override {
    return HstPtr;
  }

  Error dataUnlockImpl(void *HstPtr) override { return Plugin::success(); }

  Expected<bool> isPinnedPtrImpl(void *HstPtr, void *&BaseHstPtr,
                                 void *&BaseDevAccessiblePtr,
                                 size_t &BaseSize) const override {
    return false;
  }

  Error dataSubmitImpl(void *TgtPtr, const void *HstPtr, int64_t Size,
                       AsyncInfoWrapperTy &AsyncInfoWrapper) override {
    trace("[pimid] copy %lld bytes to the device: %p -> %p", (long long)Size,
          HstPtr, TgtPtr);
    if (TgtPtr != HstPtr)
      std::memcpy(TgtPtr, HstPtr, Size);
    return Plugin::success();
  }

  Error dataRetrieveImpl(void *HstPtr, const void *TgtPtr, int64_t Size,
                         AsyncInfoWrapperTy &AsyncInfoWrapper) override {
    trace("[pimid] copy %lld bytes from the device: %p -> %p", (long long)Size,
          TgtPtr, HstPtr);
    if (TgtPtr != HstPtr)
      std::memcpy(HstPtr, TgtPtr, Size);
    return Plugin::success();
  }

  Error dataExchangeImpl(const void *SrcPtr, GenericDeviceTy &DstGenericDevice,
                         void *DstPtr, int64_t Size,
                         AsyncInfoWrapperTy &AsyncInfoWrapper) override {
    return Plugin::error("dataExchangeImpl not supported");
  }

  Error synchronizeImpl(__tgt_async_info &AsyncInfo) override {
    return Plugin::success();
  }

  Error queryAsyncImpl(__tgt_async_info &AsyncInfo) override {
    return Plugin::success();
  }

  Error initAsyncInfoImpl(AsyncInfoWrapperTy &AsyncInfoWrapper) override {
    return Plugin::error("initAsyncInfoImpl not supported");
  }

  Error initDeviceInfoImpl(__tgt_device_info *DeviceInfo) override {
    return Plugin::error("initDeviceInfoImpl not supported");
  }

  Error createEventImpl(void **EventPtrStorage) override {
    *EventPtrStorage = nullptr;
    return Plugin::success();
  }
  Error destroyEventImpl(void *EventPtr) override { return Plugin::success(); }
  Error recordEventImpl(void *EventPtr,
                        AsyncInfoWrapperTy &AsyncInfoWrapper) override {
    return Plugin::success();
  }
  Error waitEventImpl(void *EventPtr,
                      AsyncInfoWrapperTy &AsyncInfoWrapper) override {
    return Plugin::success();
  }
  Error syncEventImpl(void *EventPtr) override { return Plugin::success(); }

  Error obtainInfoImpl(InfoQueueTy &Info) override {
    Info.add("Device Type", "PIMID PE device (/dev/pimid0)");
    Info.add("PEs", (uint64_t)NumPes);
    Info.add("Mapped data", CopyMode ? "device" : "shared");
    return Plugin::success();
  }

  bool shouldSetupDeviceEnvironment() const override { return false; };
  bool shouldSetupDeviceMemoryPool() const override { return false; };

  /// Mapped data stays in host memory unless PIMID_TARGET_MAP=device.
  bool useAutoZeroCopyImpl() override { return !CopyMode; }

  Error getDeviceStackSize(uint64_t &Value) override {
    Value = StkStride;
    return Plugin::success();
  }
  Error setDeviceStackSize(uint64_t Value) override {
    return Plugin::success();
  }
  Error getDeviceHeapSize(uint64_t &Value) override {
    Value = 0;
    return Plugin::success();
  }
  Error setDeviceHeapSize(uint64_t Value) override { return Plugin::success(); }

  pimid_t *Dev = nullptr;
  struct pimid_info Info = {};
  unsigned NumPes = 0;
  char *Block = nullptr;
  size_t BlockBytes = 0;
  uint64_t StkBase = 0, StkStride = 0;
  bool CopyMode = false;
  std::mutex Mtx;

private:
  static constexpr GV PimidGridValues = {
      1, // GV_Slot_Size
      1, // GV_Warp_Size
      1, // GV_Max_Teams
      1, // GV_Default_Num_Teams
      1, // GV_SimpleBufferSize
      1, // GV_Max_WG_Size
      1, // GV_Default_WG_Size
  };
};

Error PimidKernelTy::launchImpl(GenericDeviceTy &GenericDevice,
                                uint32_t NumThreads[3], uint32_t NumBlocks[3],
                                KernelArgsTy &KernelArgs,
                                KernelLaunchParamsTy LaunchParams,
                                AsyncInfoWrapperTy &AsyncInfoWrapper) const {
  PimidDeviceTy &D = static_cast<PimidDeviceTy &>(GenericDevice);
  PimidDeviceImageTy &Img = static_cast<PimidDeviceImageTy &>(getImage());
  struct pimid_omp_launch *L =
      reinterpret_cast<struct pimid_omp_launch *>(D.Block);
  uint32_t NArgs = KernelArgs.NumArgs; // the launch environment first
  void **Vals = static_cast<void **>(LaunchParams.Data);

  if (NArgs > PIMID_OMP_MAX_ARGS)
    return Plugin::error("kernel %s has %u arguments; the PEs take at most %d",
                         getName(), NArgs, PIMID_OMP_MAX_ARGS);

  // The PEs of this launch: the context's, or num_teams * thread_limit when
  // both clauses give fewer.
  uint32_t N = D.NumPes;
  uint64_t TL = KernelArgs.NumTeams[0], TH = KernelArgs.ThreadLimit[0];
  if (TL > 0 && TH > 0 && TL * TH < N)
    N = (uint32_t)(TL * TH);

  // The mapped sections this kernel reaches (shared mapping: host memory),
  // pinned for the launch: the k-th kernel argument after the launch
  // environment is the k-th map entry with TARGET_PARAM; literals and private
  // copies are not host ranges.
  llvm::SmallVector<struct pimid_pin_range, 16> Ranges;
  if (!D.CopyMode && KernelArgs.ArgTypes && KernelArgs.ArgSizes &&
      KernelArgs.ArgPtrs) {
    uint32_t Env = KernelArgs.Version >= OMP_KERNEL_ARG_MIN_VERSION_WITH_DYN_PTR;
    uint32_t Params = NArgs >= Env ? NArgs - Env : 0, Seen = 0;
    for (uint32_t I = 0; Seen < Params; I++) {
      int64_t T = KernelArgs.ArgTypes[I];
      if (T & OMP_TGT_MAPTYPE_TARGET_PARAM)
        Seen++;
      if (T & (OMP_TGT_MAPTYPE_LITERAL | OMP_TGT_MAPTYPE_PRIVATE))
        continue;
      if (KernelArgs.ArgSizes[I] <= 0 || !KernelArgs.ArgPtrs[I])
        continue;
      Ranges.push_back({KernelArgs.ArgPtrs[I], (size_t)KernelArgs.ArgSizes[I],
                        1});
    }
  }

  std::lock_guard<std::mutex> G(D.Mtx);
  memset(&L->zero_from, 0,
         D.BlockBytes - offsetof(struct pimid_omp_launch, zero_from));
  L->abi = PIMID_OMP_PE_ABI;
  L->n_pes = N;
  L->num_teams = (uint32_t)TL;
  L->thread_limit = (uint32_t)TH;
  L->stk_base = D.StkBase;
  L->stk_stride = D.StkStride;
  {   /* (1.13.2): the PEs' sync (system.devices[].pe_sync, PIMID_PE_SYNC) and the flags' launch key */
    static const uint32_t SyncLocal = [] {
      const char *E = getenv("PIMID_PE_SYNC");
      return (uint32_t)!(E && !strcmp(E, "central"));
    }();
    static std::atomic<uint64_t> LaunchNo{0};   /* every device of the process */
    L->sync_local = SyncLocal;
    L->launch_no = ++LaunchNo;
  }
  L->kernel = Func;
  L->nargs = NArgs;
  L->pe = reinterpret_cast<struct pimid_omp_pe *>(D.Block +
                                                  sizeof(*L));
  L->team = reinterpret_cast<struct pimid_omp_team *>(
      D.Block + sizeof(*L) + (size_t)D.NumPes * sizeof(struct pimid_omp_pe));
  for (uint32_t I = 0; I < NArgs; I++)
    L->args[I] = Vals[I];
  for (uint32_t I = NArgs; I < 6; I++)
    L->args[I] = nullptr;
  *Img.LaunchPtr = L;

  trace("[pimid] launch %s on %u PEs: %u arguments, num_teams %llu, "
        "thread_limit %llu, %zu mapped sections",
        getName(), N, NArgs, (unsigned long long)TL, (unsigned long long)TH,
        Ranges.size());
  for (size_t I = 0; I < Ranges.size(); I++)
    trace("[pimid]   section %p %zu bytes", Ranges[I].addr, Ranges[I].len);
  int R = pimid_launch_ranges(D.Dev, Img.PeMain, L, N, Ranges.data(),
                              Ranges.size());
  if (R)
    return Plugin::error("kernel %s: launch on %u PEs: %s", getName(), N,
                         strerror(-R));
  struct pimid_status St;
  int Failed = pimid_wait(D.Dev, &St);
  trace("[pimid] launch %s ended: status %u, %llu pages pinned", getName(),
        St.status, (unsigned long long)St.pinned_pages);
  if (Failed) {
    char Buf[320];
    std::string Where;
    Dl_info DI;
    if (St.status == PIMID_ST_FAULT && St.fault_rip &&
        dladdr((void *)(uintptr_t)St.fault_rip, &DI) && DI.dli_sname)
      Where = std::string(" in ") + DI.dli_sname +
              (DI.dli_fname ? std::string(" (") + DI.dli_fname + ")" : "");
    if (L->error)
      return Plugin::error("kernel %s on %u PEs: the target region uses %s, "
                           "which the PEs do not run (%s)",
                           getName(), N, peErrorName(L->error),
                           pimid_status_text(&St, Buf, sizeof(Buf)));
    return Plugin::error("kernel %s on %u PEs failed: %s%s", getName(), N,
                         pimid_status_text(&St, Buf, sizeof(Buf)),
                         Where.c_str());
  }
  return Plugin::success();
}

class PimidGlobalHandlerTy final : public GenericGlobalHandlerTy {
public:
  Error getGlobalMetadataFromDevice(GenericDeviceTy &GenericDevice,
                                    DeviceImageTy &Image,
                                    GlobalTy &DeviceGlobal) override {
    PimidDeviceImageTy &Img = static_cast<PimidDeviceImageTy &>(Image);
    void *Addr = dlsym(Img.Handle, DeviceGlobal.getName().data());
    if (!Addr)
      return Plugin::error("Failed to load global '%s'",
                           DeviceGlobal.getName().data());
    DeviceGlobal.setPtr(Addr);
    return Plugin::success();
  }
};

struct PimidPluginTy final : public GenericPluginTy {
  PimidPluginTy() : GenericPluginTy(getTripleArch()) {}

  PimidPluginTy(const PimidPluginTy &) = delete;
  PimidPluginTy(PimidPluginTy &&) = delete;

  /// One device when /dev/pimid0 answers, none otherwise.
  Expected<int32_t> initImpl() override {
    int Fd = open("/dev/pimid0", O_RDWR | O_CLOEXEC);
    if (Fd < 0)
      return 0;
    struct pimid_query Q;
    memset(&Q, 0, sizeof(Q));
    int Ok = !ioctl(Fd, PIMID_IOC_QUERY, &Q) &&
             Q.abi_version == PIMID_ABI_VERSION && Q.num_pes > 0;
    close(Fd);
    return Ok ? 1 : 0;
  }

  Error deinitImpl() override { return Plugin::success(); }

  GenericDeviceTy *createDevice(GenericPluginTy &Plugin, int32_t DeviceId,
                                int32_t NumDevices) override {
    return new PimidDeviceTy(Plugin, DeviceId, NumDevices);
  }

  GenericGlobalHandlerTy *createGlobalHandler() override {
    return new PimidGlobalHandlerTy();
  }

  uint16_t getMagicElfBits() const override {
    return utils::elf::getTargetMachine();
  }

  bool isDataExchangable(int32_t SrcDeviceId, int32_t DstDeviceId) override {
    return false;
  }

  Expected<bool> isELFCompatible(uint32_t, StringRef) const override {
    return true;
  }

  Triple::ArchType getTripleArch() const override { return Triple::x86_64; }

  const char *getName() const override { return GETNAME(TARGET_NAME); }
};

template <typename... ArgsTy>
static Error Plugin::check(int32_t Code, const char *ErrMsg, ArgsTy... Args) {
  if (Code == 0)
    return Error::success();

  return createStringError<ArgsTy..., const char *>(
      inconvertibleErrorCode(), ErrMsg, Args..., std::to_string(Code).data());
}

} // namespace plugin
} // namespace target
} // namespace omp
} // namespace llvm

extern "C" {
llvm::omp::target::plugin::GenericPluginTy *createPlugin_pimid() {
  return new llvm::omp::target::plugin::PimidPluginTy();
}
}
