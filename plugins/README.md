# icount_breakpoint

The QEMU TCG plugin hfim loads to measure a golden run and to stop
an injection run at its point. hfim builds the argument string; this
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
the file after sending QMP stop and before awaiting its reply. Conditions:

- an instruction count (`target_icount`), for icount mode;
- the K-th execution of one PC (`target_pc`, `target_pc_hits`), for a
  large breakpoint-mode hit instance, which gdb would otherwise count with
  one machine stop per hit. Only that instruction carries a callback.

On an SMP guest with N vCPUs, harts that reach the target PC during the
last 2N visits before the trigger wait on their already counted visits. Until
the trigger fires, one waiter can proceed each millisecond so a guest
with idle harts or a shared lock can still make progress. When it fires,
waiters stay parked until release or expiry. Each wait is capped at two
seconds. This can change scheduling near the stop. Other code continues
in parallel, and a late hit still invalidates an exact stop. Hosts without
a witness cannot verify the stop.

The file says what fired: `instruction <n>`, `pc_hit <n>`, or
`fim_exit <n>` when the program reached `fim_exit` before an armed PC hit.

With `witness=<path>`, the plugin also says where the machine really
stopped, so the campaign can refuse a stop that did not land on the
instruction that fired. The file is opened (created, truncated) when the
plugin is installed and stays open; if it cannot be opened, or the path
does not fit, the plugin refuses to install and QEMU does not start. It
gets one record a line:

- `fired <what> <n>`: written before the trigger file, so it is there
  whenever the trigger is.
- `released`: the campaign removed the trigger file within the 2 s hold
  (including during the last poll's sleep).
- `expired`: the hold ran out with the trigger file still there, so the
  vCPU ran on from the instruction that fired.
- `overshot <n>`: with `target_icount`, an instruction after the one that
  fired started executing (count `n`). Read before the campaign resumes
  the machine, it means the pause landed past the target, for example at
  the end of a translation block. The check stays on every instruction
  until it fires once, and works with and without `-icount`.
- `hit pc_hit <n>`: with `target_pc_last=<K>`, `target_pc` was hit again
  after the trigger, hit `n <= K`, counted over every vCPU like the
  trigger's. One record per hit, always after `fired`, so the campaign
  knows the exact count wherever the machine pauses or stops.
- `overshot pc_hit <n>`: with `target_pc`, `target_pc` was hit again after
  the drawn hit (after hit `K` with `target_pc_last=<K>`), on any vCPU. The hit count spans every vCPU, and so does
  this check: `n` is the next hit after the drawn one, so a vCPU that
  fires and parks while another takes the later hits is caught too. The
  target-PC callback stays armed after the trigger until this is
  recorded, once, always after `fired`. Read before the campaign resumes,
  it means the pause did not land on the drawn hit, so the campaign
  refuses the stop with or without a precise setting.
- `closed pc_hit <n>`: with `target_pc`, after the trigger the window
  closed (the first `fim_exit`) with `n` hits counted. Hits after it are
  not counted, as in the golden's window, and a stop after it is outside
  the window, so the campaign refuses it.
- `unverified <reason>`: the hold ended and the trigger file could not be
  checked (an error other than "no such file", such as no search
  permission on its directory). Only a missing file counts as a release,
  so this stop is not certified.
- `hang <n>`: the hang cutoff ended the run at count `n`, written before
  the marker file and before QEMU exits. The witness is named per launch,
  unlike a `-D` log, which workers can share, QEMU can rename (`%d`) and a
  container can keep to itself.

A stop is good only on `fired` and `released` with none of `expired`,
`overshot` or `unverified`: a missing record never reads as a good stop.
A record that cannot be written (a full disk) prints
`[icount] WITNESS write failed` on the plugin log and on QEMU's stderr.
The hang cutoff's `HANG cutoff` line also goes to QEMU's stderr. Without `witness=` the plugin writes no witness records.

## Arguments

| Argument | Meaning |
|---|---|
| `output=<path>` | write the counts JSON there on exit |
| `fim_init_addr=<hex>`, `fim_exit_addr=<hex>` | the window; with both, the per-PC histogram is on. With `target_pc`, hits count only inside `[fim_init, fim_exit)`, the golden histogram's window: a target at either marker's address is counted after the marker, as the histogram counts it. The first vCPU to reach fim_exit closes the window on every vCPU before its own trigger or record, and only that one handles it: a hit another vCPU takes after it is not counted, so `fired fim_exit <n>` and `closed pc_hit <n>` carry the final count |
| `instrument_lo=<hex>`, `instrument_hi=<hex>` | attach the per-PC callback only to `[lo, hi)`, the program's code. The histogram is the same (nothing else runs inside the window); firmware that runs before the program does not pay for it |
| `target_icount=<n>`, `trigger=<path>` | fire on that instruction count |
| `target_pc=<hex>`, `target_pc_hits=<n>`, `trigger=<path>` | fire on the n-th execution of that PC, counted over every vCPU; n counts from 1, and a `target_pc` without it is refused at install |
| `target_pc_last=<K>` (with `witness`) | a counted stop: the trigger fires a little before hit `K`, every later hit up to `K` is recorded (`hit pc_hit <n>`) and hit `K+1` is the overshoot. While the trigger holds its vCPU, a vCPU that takes a later hit waits for the hold to end, so the other vCPUs add at most one hit each before the pause |
| `witness=<path>` | record where a trigger's stop really landed (see above) |
| `prearm_icount=<n>`, `prearm_file=<path>` | signal ahead of `target_icount` without stopping |
| `hang_icount=<n>`, `hang_trigger=<path>` | past that count, write the file and end QEMU (hang cutoff) |
| `mode=`, `target=` | old arguments, ignored |

A run that arms only `target_pc` skips the per-instruction counter, so it
runs at full speed everywhere but that one PC. Unknown arguments are
ignored, so a newer hfim talking to an older plugin degrades rather
than fails.

## Build

Against the QEMU it will be loaded into (the plugin API is versioned):

```bash
make -C plugins QEMU_BUILD_DIR=/path/to/qemu/build
```

`install.sh` and the `Dockerfile` do this for the packaged QEMU. hfim
looks for the plugin in `<directory of qemu-system-*>/plugins/` first.

`make -C plugins test` builds and runs the unit tests of the stop
witness against the plugin source.

Replace a deployed `.so` by writing a new file and renaming it over the
old one, not by copying onto it: a running QEMU has the old one mapped.
