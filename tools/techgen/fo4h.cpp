// PIMID 1.14 WS1 S3: CACTI FO4 of a table (read as tech_params/22nm.dat in the cwd, drawn at the node given)
// build: g++ -std=c++17 -O1 -I../../external/cacti -o fo4h fo4h.cpp ../../build/external/cacti/libcacti7.a -lpthread
#include "cacti_interface.h"
#include "parameter.h"
void init_tech_params(double technology, bool is_tag);
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include "basic_circuit.h"
int main(int argc, char** argv) {
  if (argc < 5) { fprintf(stderr, "fo4h DIR NODE_NM DEVICE_TYPE TEMP_K\n"); return 2; }
  if (chdir(argv[1])) { perror("chdir"); return 2; }
  static InputParameter ip{};
  pimid_set_node(&ip, atof(argv[2]));
  int dt = atoi(argv[3]);
  ip.data_arr_ram_cell_tech_type = ip.data_arr_peri_global_tech_type = dt;
  ip.tag_arr_ram_cell_tech_type = ip.tag_arr_peri_global_tech_type = dt;
  ip.temp = atoi(argv[4]); ip.num_die_3d = 1;
  g_ip = &ip;
  init_tech_params(ip.F_sz_um, false);
  printf("FO4 %.6e kinv %.6e R_nch_on %.6e ohm-um Vdd %.3f F %.3f\n", g_tp.FO4, g_tp.kinv, g_tp.peri_global.R_nch_on, g_tp.peri_global.Vdd, ip.F_sz_nm);
  double w=g_tp.min_w_nmos_, cg=gate_C(w*(1+pmos_to_nmos_sz_ratio()),0.0);
  printf("min_w_nmos %.4g um, inverter gate C %.4g fF, Ion*W %.4g uA, CV^2 %.4g fJ, l_phy %.4g um\n", w, cg*1e15, g_tp.peri_global.I_on_n*w*1e6, cg*g_tp.peri_global.Vdd*g_tp.peri_global.Vdd*1e15, g_tp.peri_global.l_phy);
  return 0;
}
