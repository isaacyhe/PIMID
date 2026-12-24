# Validation records

A parameter record (a file under `params/`, such as `params/host/zen4-epyc-9684x.yaml` or `params/dram/ddr5.yaml`) may
have a validation record beside it: `params/validity/<kind>/<preset>.yaml`, where `<kind>/<preset>` is the record's
own place under `params/`. The validation record says what parts of the parameter record were checked, against what,
over which configurations, with what tolerance and what result. The parameter records themselves are not changed by
this, so their hashes stay the same.

## What a run prints

At the end of a run that succeeded, lines starting `[validity]`:

```
[validity] host/zen4-epyc-9684x: 1 part(s), 1 check(s) (params/validity/host/zen4-epyc-9684x.yaml)
[validity]   l3.other_die: EXPECT_l3b (fa9c09f8): pass; load to use (ns) 70.1, tolerance 15 %; measured on ...; release 1.14.27
[validity]   WARNING: system.hosts[0].num_cores = 128, outside what EXPECT_l3b checked for l3.other_die (1 to 96)
[validity] dram/ddr5: no validation record
[validity] 1 of 2 parameter record(s) this run read carry a validation record; 1 warning(s)
```

- One line per parameter record the run read, in the order it first read them; a record without a validation record
  is named as such.
- Per check: the frozen test and the first eight digits of its SHA-256, the result, the quantity and value, the
  tolerance, the source (`against` a published source, or `measured on` a machine), and the release it was scored on.
- A warning for each configuration value outside a range a check covered, with its place in the configuration.
- `simulation.validity_report: off` turns the lines off (and the records are then not read).

"Outside a range" compares the values the configuration file gives. A key the file does not set takes the preset's or
the default value; it counts as inside unless the range says `absent: outside`. Values the simulation measures are
not compared. In a range for a host record, a key under `system.hosts[]` covers only the hosts that name that preset.

## The record

```yaml
validity: 1                      # the schema version
subject: { kind: host, preset: zen4-epyc-9684x }   # must be the file's own place
parts:
  - part: l3.other_die           # a name, printed as given
    checks:
      - test: EXPECT_l3b         # the frozen test
        sha256: fa9c09f8...      # its SHA-256, 64 lower-case hexadecimal digits
        measured: EPYC 9684X, l3m after   # or  against: <published source, with its citation>
        quantity: load to use (ns)
        value: 70.1
        tolerance_pct: 15
        result: pass             # pass | miss | partial
        release: 1.14.27
        note: optional words
        range:                   # the configurations the check covered
          - key: system.hosts[].num_cores
            min: 1
            max: 96
          - { key: memory.technology, values: [DDR5] }
          - { key: "system.hosts[].cache.l3_kb", min: 98304, max: 98304, absent: inside }
```

- `range` lists configuration keys with either `values` (words, case ignored) or `min` and/or `max` (numbers,
  inclusive), and optionally `absent: inside | outside`.
- Every key must be one the simulator reads; a record naming another stops the run (rc 2) with the key named. So do a
  missing or unknown field, a wrong result word, a malformed hash, and a record in the wrong place. Every record under
  `params/validity/` is checked when the configuration is read, whether the run uses it or not.
- In the flow style `{ ... }`, quote a key that contains `[]`; in the block style it needs no quotes.

The unit tests are in `tests/validity/` (see its README).
