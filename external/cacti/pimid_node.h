/* PIMID 1.14 (WS1 S2): the node label and the geometric scale.
 *
 * A process node's name N is a label; the size every geometry is drawn at (device widths, cells in F^2, wire
 * pitches) is the geometric scale F_geo(N), the feature size at which the published 6T SRAM bitcell area A(N)
 * equals 22 nm's (0.092 um^2):
 *     F_geo(N) = 22 nm x sqrt(A(N) / 0.092 um^2).
 * At and above 22 nm, where CACTI's tables are, F_geo(N) = N. At 7 nm, ASAP7's 6T bitcell "122" (the cell of its
 * SRAM macros; 108 x 270 nm = 0.02916 um^2, from the macro layout) gives F_geo(7) = 12.39 nm. Between 7 and 22 nm
 * no open bitcell is published (FreePDK15 has none): F_geo is interpolated log-log between those two anchors
 * (15 nm -> 18.1 nm). Below 7 nm nothing is priced (main.cpp refuses such a node).
 *
 * The label N keeps choosing the device tables and every published node row (cell libraries, energy trends, the
 * UCIe rows) and is what the run prints; F_sz_nm / F_sz_um hold F_geo. */
#ifndef PIMID_NODE_H
#define PIMID_NODE_H
#include <cmath>

static const double PIMID_GEO_A22_UM2 = 0.092;     /* 22 nm 6T bitcell, the reference of F_geo */
static const double PIMID_GEO_A7_UM2  = 0.02916;   /* ASAP7 6T bitcell 122: 108 x 270 nm */

static inline double pimid_geo_nm(double node_nm)
{
	if (!(node_nm > 0) || node_nm >= 22.0) return node_nm;
	const double g7 = 22.0 * std::sqrt(PIMID_GEO_A7_UM2 / PIMID_GEO_A22_UM2);   /* 12.386 nm */
	if (node_nm <= 7.0) return g7 * node_nm / 7.0;   /* not reached: nodes below 7 nm are refused */
	const double t = std::log(node_nm / 7.0) / std::log(22.0 / 7.0);
	return std::exp(std::log(g7) + t * (std::log(22.0) - std::log(g7)));
}
#endif
