# icount_breakpoint

The QEMU TCG plugin hfim-core loads to measure a golden run and to stop
an injection run at its point. hfim-core builds the argument string; this
lists what each argument does.

## What it does

**Count** (golden run). Counts executed instructions, notes the count at
`fim_init` and `fim_exit`, and between the two keeps a per-PC histogram:
how many times each instruction ran. On exit it writes JSON:

```json
{
  "total_instructions": 93755140,
  "fim_init_icount": 9581676,
  "fim_exit_icount": 93755100,
  "total_instructions_raw": 93755140,
  "window_hits": { "0x80000330": 409920, "...": 1 }
}
```

`window_hits` is what a breakpoint-mode campaign draws its injection PC
and hit instance K from. The histogram is shared by every vCPU and taken
under a lock, since under MTTCG each vCPU is a host thread.

**Trigger** (injection run). When the armed condition is met the plugin
writes the trigger file and holds that vCPU until the campaign removes
the file, which it does once it has paused the VM over QMP. Conditions:

- an instruction count (`target_icount`), for icount mode;
- the K-th execution of one PC (`target_pc`, `target_pc_hits`), for a
  large breakpoint-mode hit instance, which gdb would otherwise count with
  one machine stop per hit. Only that instruction carries a callback.

The file says what fired: `instruction <n>`, `pc_hit <n>`, or
`fim_exit <n>` when the program reached `fim_exit` before an armed PC hit.

## Arguments

| Argument | Meaning |
|---|---|
| `output=<path>` | write the counts JSON there on exit |
| `fim_init_addr=<hex>`, `fim_exit_addr=<hex>` | the window; with both, the per-PC histogram is on. With `target_pc`, hits count only after `fim_init` |
| `instrument_lo=<hex>`, `instrument_hi=<hex>` | attach the per-PC callback only to `[lo, hi)`, the program's code. The histogram is the same (nothing else runs inside the window); firmware that runs before the program does not pay for it |
| `target_icount=<n>`, `trigger=<path>` | fire on that instruction count |
| `target_pc=<hex>`, `target_pc_hits=<n>`, `trigger=<path>` | fire on the n-th execution of that PC, counted over every vCPU |
| `prearm_icount=<n>`, `prearm_file=<path>` | signal ahead of `target_icount` without stopping |
| `hang_icount=<n>`, `hang_trigger=<path>` | past that count, write the file and end QEMU (hang cutoff) |
| `mode=`, `target=` | old arguments, ignored |

A run that arms only `target_pc` skips the per-instruction counter, so it
runs at full speed everywhere but that one PC. Unknown arguments are
ignored, so a newer hfim-core talking to an older plugin degrades rather
than fails.

## Build

Against the QEMU it will be loaded into (the plugin API is versioned):

```bash
make -C plugins QEMU_BUILD_DIR=/path/to/qemu/build
```

`install.sh` and the `Dockerfile` do this for the packaged QEMU. hfim-core
looks for the plugin in `<directory of qemu-system-*>/plugins/` first.

Replace a deployed `.so` by writing a new file and renaming it over the
old one, not by copying onto it: a running QEMU has the old one mapped.
