# QEMU icount_breakpoint Plugin

This QEMU TCG plugin provides deterministic instruction counting for fault injection campaigns. It mirrors the SOFIA framework's instruction counting approach.

## Overview

The plugin counts all executed instructions during benchmark execution, detects when the `fim_init` function is called (marking the start of application code), and writes the results to a JSON file on exit. This data is used by FIM campaigns to determine the injection window `[fim_init_icount, total_instructions]`, ensuring faults are injected during computation rather than initialization.

**Note**: An earlier version included BREAKPOINT mode for pausing at specific instruction counts, but this was removed because QEMU plugins cannot reliably pause VM execution across all QEMU versions. FIM now uses GDB's `interrupt_execution()` with timer-based injection instead.

## Building

### Prerequisites

- QEMU development headers (`qemu-plugin.h`)
- GLib development headers
- pkg-config
- gcc

On Debian/Ubuntu:
```bash
sudo apt-get install libglib2.0-dev pkg-config gcc
```

### Compile

```bash
make -C fim/plugins/
```

This produces `libicount_breakpoint.so` in the `fim/plugins/` directory.

## Usage

### COUNT Mode

Use during golden runs to measure total instruction count and identify when application code begins (fim_init).

```bash
qemu-system-riscv64 \
  -M virt -cpu c906fdv -m 256M -nographic \
  -kernel build/quicksort_dmr/bin/quicksort_dmr.elf \
  -plugin fim/plugins/libicount_breakpoint.so,output=/tmp/icount.json,fim_init_addr=0x80000608
```

**Arguments:**
- `output=<filepath>` - Path for JSON output (required)
- `fim_init_addr=<hex_address>` - Address of fim_init function (optional, hex format with 0x prefix)

**Output format** (`icount.json`):
```json
{
  "total_instructions": 15234567,
  "fim_init_icount": 123456
}
```

### Legacy BREAKPOINT Mode (Removed)

Earlier versions supported BREAKPOINT mode to pause at specific instruction counts, but this was removed due to architectural limitations. QEMU plugins cannot reliably request VM stops across all QEMU versions. FIM campaigns now use:

1. **Timer-based injection**: `continue()` for calculated duration + `interrupt_execution()`
2. **Breakpoint-based injection**: GDB breakpoints at random `.text` addresses

Both approaches provide the same deterministic, reproducible fault injection while avoiding plugin limitations.

## Integration with FIM Framework

### Golden Run (task-061)

The golden run uses COUNT mode:

1. Resolve `fim_init` address from ELF symbol table
2. Launch QEMU with COUNT mode plugin
3. After benchmark completes, read `icount.json`
4. Store `total_instructions` and `fim_init_icount` in `trace.json`

### Injection Campaign (task-062)

Campaigns use BREAKPOINT mode:

1. Load `fim_init_icount` and `total_instructions` from golden data
2. PRNG selects random count in `[fim_init_icount, total_instructions]`
3. Start QEMU with BREAKPOINT mode, target set to selected count
4. Restore checkpoint, continue execution
5. Plugin pauses CPU at target count
6. GDB injects fault
7. Continue execution to completion

## Implementation Details

### Performance

The plugin uses QEMU's scoreboard API with inline counters (`QEMU_PLUGIN_INLINE_ADD_U64`) for minimal overhead. Instruction counting adds ~5-10% overhead compared to native QEMU execution.

### Multi-vCPU Support

The plugin tracks per-vCPU instruction counts and aggregates them for threshold checking. This ensures correct behavior with SMP targets.

### Signal Handling

In BREAKPOINT mode, the plugin raises `SIGTRAP` to notify the debugger. This is reliable across QEMU versions and architectures.

### Precision

Instruction counts are accurate to the TB (Translation Block) granularity. The plugin checks the threshold at each TB boundary, so the actual stop point may be a few instructions past the target (typically 1-10 instructions).

## Troubleshooting

### Plugin fails to load

**Symptom**: `qemu-system-riscv64: -plugin: could not load plugin`

**Solutions:**
- Check that `libicount_breakpoint.so` exists in the specified path
- Verify plugin was compiled for the correct architecture
- Check QEMU version compatibility (requires QEMU 5.0+)

### COUNT mode: no output file

**Symptom**: `icount.json` not created after QEMU exits

**Solutions:**
- Verify `output=` path is writable
- Check QEMU logs for plugin error messages
- Ensure benchmark actually completes (doesn't hang)

### BREAKPOINT mode: CPU doesn't stop

**Symptom**: Execution completes without hitting breakpoint

**Solutions:**
- Check that `target` count is within `[fim_init_icount, total_instructions]` range
- Verify GDB is connected and listening for signals
- Check that QEMU was started with `-S -gdb tcp::PORT`

### fim_init not detected

**Symptom**: `fim_init_icount: 0` in output

**Solutions:**
- Verify `fim_init_addr` matches the actual function address in ELF
- Check with: `objdump -t <elf> | grep fim_init`
- Ensure fim_init is actually called during execution (not dead code)

## Testing

### Quick test: COUNT mode

```bash
# Build and run
make -C fim/plugins/
qemu-system-riscv64 -M virt -cpu c906fdv -m 256M -nographic \
  -kernel build/quicksort_dmr/bin/quicksort_dmr.elf \
  -plugin fim/plugins/libicount_breakpoint.so,mode=count,output=/tmp/test.json,fim_init_addr=0x80000608

# Verify output
cat /tmp/test.json
# Should show: {"total_instructions": <large number>, "fim_init_icount": <smaller number>}
```

### Quick test: BREAKPOINT mode

```bash
# Terminal 1: Start QEMU with plugin
qemu-system-riscv64 -M virt -cpu c906fdv -m 256M -nographic \
  -kernel build/quicksort_dmr/bin/quicksort_dmr.elf \
  -S -gdb tcp::1234 \
  -plugin fim/plugins/libicount_breakpoint.so,mode=breakpoint,target=100000

# Terminal 2: Connect GDB
riscv64-unknown-linux-gnu-gdb build/quicksort_dmr/bin/quicksort_dmr.elf
(gdb) target remote :1234
(gdb) continue
# Should stop near instruction 100000
(gdb) info registers pc
```

## References

- QEMU Plugin API: https://qemu.readthedocs.io/en/latest/devel/tcg-plugins.html
- SOFIA Framework: Papageorgiou et al., "SOFIA: An automated framework for soft error resilience"
- FIM Implementation Plan: `FIM_PLAN.md`
