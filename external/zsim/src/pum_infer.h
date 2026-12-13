/* (1.14.21) PuM inference: a warn-only detector (pim.pe.pum.infer: off|warn).
 *
 * With warn, every alu_core PE's block, load and store calls inside the ROI are
 * watched and the regions a PuM unit could have served are reported at the ROI
 * end: a bulk copy or fill (RowClone), a bitwise operation over arrays (Ambit),
 * an elementwise integer operation (SIMDRAM).  The detector only observes: it
 * changes no timing, no counter and no power.  With off (the default) nothing
 * here runs: the core's call table is the unmodified one.
 *
 * The hook is the ALU core's call table: pumInferWrap puts a thin observing
 * wrapper in front of the three calls when warn is set, so with off the hot
 * path is literally unchanged.  See docs/pum.md "Inference". */
#ifndef PIMID_PUM_INFER_H
#define PIMID_PUM_INFER_H

#include <cstdint>

struct InstrFuncPtrs;
class PEMemoryInterface;

namespace pimid {

struct PimidPumParams;

extern int g_pumInferMode;   /* 0 off, 1 warn; set once at start-up */
inline bool pumInferActive() { return g_pumInferMode != 0; }

/* start-up: the configured mode (sys.hierarchy.pumInfer) */
void pumInferConfigure(int mode);
/* ALUCore::GetFuncPtrs, only when active: observe through the PE's call table */
void pumInferWrap(InstrFuncPtrs& f, uint32_t srcId, PEMemoryInterface* mi);
/* ALUCore::markRoiBegin, only when active: the PE's ROI starts here */
void pumInferRoiBegin(uint32_t srcId);
/* ALUCore::pumOp, only when active: one API operation was accepted (its regions are served) */
void pumInferServed(uint32_t srcId, PEMemoryInterface* mi, const PimidPumParams& p, bool localOperands, bool sameBank);
/* pumReportRoi, only when active: judge every loop and print the report once */
void pumInferReportRoi();

}  // namespace pimid

#endif  // PIMID_PUM_INFER_H
