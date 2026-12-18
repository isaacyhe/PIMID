# Host memory address map tests

Checks of the host memory's address maps (`external/ramulator/src/addr_mapper/impl/pimid_host_map.h`: `bitslice`,
`fold5`, `intel4`, `amd_df4`), the code the host-only replayed controller runs.

```
g++ -O2 -std=c++17 -I ../../external/ramulator/src -o hostmap_dump hostmap_dump.cpp
python3 hostmap_check.py ./hostmap_dump 1000000
```

- `hostmap_dump.cpp` decodes byte addresses with `pimid_host_map.h` for a given DDR4/DDR5 organisation.
- `hostmap_check.py` decodes the same random addresses with a reference written from the maps' rules (not from the
  C++) and compares every field (channel, column, rank, bank group, bank, row), for one- and two-rank parts and for
  power-of-two and other channel counts. For `amd_df4` it also takes each address's memory controller and
  normalised address back to the system address through `atl_df4.py` and requires the original address. Negative
  controls check that a wrong map and a wrong controller are caught. Exit status 0 = pass.
- `atl_df4.py` is a line-by-line Python port of the Linux kernel's AMD address translation library
  (`drivers/ras/amd/atl`, Linux v6.12; GPL-2.0-or-later) for the Data Fabric 4 modes of one socket: 1, 2, 4 and 8
  controllers (`denorm_addr_common`, `df4_dehash_addr`) and 3, 5, 6, 10 and 12 (`denorm_addr_df4_np2`).
