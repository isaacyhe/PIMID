# Validation checks

`scripts/pimid-check` reruns and scores the frozen validation checks of this release on any build.

```
scripts/pimid-check list
scripts/pimid-check run   --set quick|full [--tests ID,...] [--jobs N] [--out DIR] [--print-commands]
scripts/pimid-check score --out DIR [--tests ID,...]
```

- `list`: each test, its set, cells and criteria, and whether its frozen file is the recorded one.
- `run`: runs the cells of the tests in the set (`quick`: cells that finish in minutes; `full`: every cell, including
  system-mode cells that take cluster hours) with `build/pimid`, `--jobs` at a time, into `DIR/<test>/<cell>/`
  (`out.log`, the cell's configuration, and `rc` with the exit code and wall seconds). `--print-commands` prints one
  command per cell instead, for a cluster job array.
- `score`: one line per criterion, then the counts and the criteria whose result differs from the ledger:

```
PASS L3/L2 M1 outside 80-128 MB within 15 %: ... , recorded PASS 1.14.27
MISS L3/L3 M3b within 15 %: -33.9 % (44.85 against 67.87 ns), recorded MISS 1.14.27
REPORTED L3/M3a reported only
1 PASS, 1 MISS, 0 NOT SCORED; 0 differ from the ledger
```

  A miss the ledger records is printed as a miss and is not a difference. The exit code is 0 when every result equals
  the ledger's, 1 otherwise, 2 when a file of the suite is malformed.

## The tree

```
validation/
  frozen/<file>.md        the frozen test, written before the code and numbers it scores
  frozen/SHA256SUMS       sha256sum lines for the frozen files
  tests/<id>.yaml         one test: its frozen file and hash, set, cells, criteria
  configs/...             the cells' configurations ({ROOT}: this tree, {OUT}: the cell's run folder)
  scorers/<name>.py       score(criterion, run_dir, reference) -> (passed, "what was compared")
  reference/<name>.csv    the reference numbers; every row has a citation column
  ledger.csv              test,criterion,result,release: each criterion's recorded result
```

A test file:

```yaml
id: L3                       # the file name without .yaml
title: L3 of the EPYC 9684X host
frozen: EXPECT_l3.md
sha256: d41738...            # must equal SHA256SUMS and the file itself
set: full                    # quick | full
cells:
  - { name: m1_16, config: configs/l3/m1_16.yaml, timeout_s: 70000 }
criteria:
  - { name: L2, text: "M1 outside 80-128 MB within 15 %", scorer: l3, reference: l3 }
  - { name: M3a, text: "reported only", scorer: l3, scored: false }
```

- A test whose frozen file does not match its recorded hash is neither run nor scored: `FROZEN FILE CHANGED <id>`.
- A scorer that cannot read its cells gives `NOT SCORED` with the reason; that counts as a difference from the ledger.
- A reference row without a citation stops the command.

The validation records that the end of every run lists (`[validity]` lines) are described in [validity.md](validity.md).
