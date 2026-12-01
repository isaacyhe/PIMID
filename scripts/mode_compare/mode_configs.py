#!/usr/bin/env python3
"""Write the configurations of the SE-mode / OS-mode comparison.

    mode_configs.py OUTDIR [--host-tree TREE] [--launch driver|user_ring|resident|user_ring:interrupt]

Co-simulation (host plus PIM device): for each device memory (DDR5, HBM3) and PE count (1, 8, 64):
  <mem>_pe<N>_app.yaml       os: none   (SE mode)
  <mem>_pe<N>_os.yaml        os: linux  (OS mode, deterministic snapshot); otherwise the same file
  <mem>_pe<N>_appnospm.yaml  SE mode with the PE scratchpad set to none (pim.pe.spm_bytes: 0): the
                             attribution cell for OS mode, where the kernels' scratchpad requests are not served
The system is examples/cosim/host_device_basic.yaml with the device's memory technology and PE count set.
--launch sets the OS-mode files' system.devices[].launch (and user_ring's launch_config.completion after a
colon); driver, the default, writes no key.

Host alone (with --host-tree, a tree that has examples/host_only_linux.yaml):
  host4_app.yaml             examples/cosim/baseline_host_4core.yaml as it is (SE mode; run with PIMID_COSIM_NO_OFFLOAD=1)
  host4_os.yaml              the same with os: linux (OS mode; run with PIMID_COSIM_NO_OFFLOAD=1)
  hostalone_os.yaml          examples/host_only_linux.yaml (OS mode, a host with no device)

MPI between host ranks (with --host-tree and --mpi-ranks R): the 4-core baseline with R + 1 cores (one more core than
ranks, so that no rank shares its CPU with the guest's other work), run with PIMID_COSIM_NO_OFFLOAD=1:
  hostmpi<R>_se.yaml         SE mode: PIMID's MPI, the ranks are threads
  hostmpi<R>_os.yaml         OS mode, os_config.mpi_runtime: pimid (the ranks are threads, as in SE mode)
  hostmpi<R>_osmpich.yaml    OS mode, os_config.mpi_runtime: mpich (the ranks are MPICH processes)
"""
import os
import sys

BASE = """# Mode comparison, {mem} device, {n} PE(s), {mode}: examples/cosim/host_device_basic.yaml
# with the device's memory technology and PE count set. The SE-mode and OS-mode files differ
# only in the host's os key (and os_config).
system:
  hosts:
    - name: host
{os}      core_type: in_order_core
      num_cores: 1
      frequency_mhz: 2000
      tech_node_nm: 22
      cache:
        l1d_kb: 32
        l1i_kb: 32
        l2_kb: 256
      memory:
        technology: DDR5

  devices:
    - name: device
      attachment: internal
      frequency_mhz: 500
      tech_node_nm: 22
      pe_type: alu_core
      num_pes: {n}
      pim:
        placement:
          level: BANK
        mc:
          type: simple
{spm}      memory:
        technology: {mem}
      noc:
        model: detailed

  network:
    topology: crossbar
    model: detailed
"""

OS_APP = "      os: none\n"
OS_LINUX = "      os: linux\n      os_config:\n        snapshot_deterministic: true\n"
NOSPM = "        pe:\n          spm_bytes: 0\n"


def add_os(text, marker):
    """Insert os: linux (deterministic snapshot) after the first line equal to marker."""
    out, done = [], False
    for line in text.splitlines(True):
        out.append(line)
        if not done and line.rstrip("\n") == marker:
            out.append(OS_LINUX)
            done = True
    if not done:
        raise SystemExit("mode_configs.py: no line %r" % marker)
    return "".join(out)


def set_cores(text, n):
    if "      num_cores: 4\n" not in text:
        raise SystemExit("mode_configs.py: no 'num_cores: 4' line in the baseline")
    return text.replace("      num_cores: 4\n", "      num_cores: %d\n" % n, 1)


def main():
    out = sys.argv[1]
    host_tree = sys.argv[sys.argv.index("--host-tree") + 1] if "--host-tree" in sys.argv else None
    ranks = [int(x) for x in sys.argv[sys.argv.index("--mpi-ranks") + 1].split(",")] if "--mpi-ranks" in sys.argv else []
    launch = sys.argv[sys.argv.index("--launch") + 1] if "--launch" in sys.argv else "driver"
    model, _, completion = launch.partition(":")
    lkeys = ""
    if model != "driver":
        lkeys = "      launch: %s\n" % model
        if completion:
            lkeys += "      launch_config:\n        completion: %s\n" % completion
    os.makedirs(out, exist_ok=True)
    for mem in ("DDR5", "HBM3"):
        for n in (1, 8, 64):
            for mode, osl, spm in (("app", OS_APP, ""), ("os", OS_LINUX, ""), ("appnospm", OS_APP, NOSPM)):
                p = os.path.join(out, "%s_pe%d_%s.yaml" % (mem.lower(), n, mode))
                label = {"app": "SE mode", "os": "OS mode", "appnospm": "SE mode, no PE scratchpad"}[mode]
                text = BASE.format(mem=mem, n=n, mode=label, os=osl, spm=spm)
                if mode == "os" and lkeys:
                    text = text.replace("      num_pes: %d\n" % n, "      num_pes: %d\n" % n + lkeys, 1)
                with open(p, "w") as f:
                    f.write(text)
    if host_tree:
        with open(os.path.join(host_tree, "examples/cosim/baseline_host_4core.yaml")) as f:
            b4 = f.read()
        with open(os.path.join(out, "host4_app.yaml"), "w") as f:
            f.write(b4)
        with open(os.path.join(out, "host4_os.yaml"), "w") as f:
            f.write(add_os(b4.replace("      os: linux\n", ""), "      num_cores: 4"))
        with open(os.path.join(host_tree, "examples/host_only_linux.yaml")) as f:
            ho = f.read()
        with open(os.path.join(out, "hostalone_os.yaml"), "w") as f:
            f.write(add_os(ho.replace("      os: linux\n", ""), "      num_cores: 4"))
        for r in ranks:
            c = set_cores(b4.replace("      os: linux\n", ""), r + 1)
            marker = "      num_cores: %d" % (r + 1)
            with open(os.path.join(out, "hostmpi%d_se.yaml" % r), "w") as f:
                f.write(c)
            with open(os.path.join(out, "hostmpi%d_os.yaml" % r), "w") as f:
                f.write(add_os(c, marker))
            with open(os.path.join(out, "hostmpi%d_osmpich.yaml" % r), "w") as f:
                f.write(add_os(c, marker).replace("        snapshot_deterministic: true\n",
                                                  "        snapshot_deterministic: true\n        mpi_runtime: mpich\n", 1))
    print("wrote", out)


if __name__ == "__main__":
    main()
