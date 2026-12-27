## Contents

This folder contains code with can instantiate multiple CPU emulator kinds.

- Supports: Dynarmic, R12L1 and Dyncom.
- Removed: Unicorn **(But thanks a lot!)**

## Notice about some backends

### Dyncom

Dyncom is a CPU interperter modified from SkyEye interpreter and with added ARMv6K support from Citra team. It is brought to here for debugging purposes. The license of all files still remains from Citra team, under **GPLv2**.

The version here contains some fixes:
- ADD/SUB PC should not use aligned by word address. Address should be kept sane.
- ADR instructions that got translated to ADD/SUB are now detected, and the execute process will aligned current PC by word unit.
- System calls should also reload NZCVT flags.

### R12L1

**R**ecompiler for **12L1** (EKA2L1), is an ARM to ARM translator, with only 32-bit guest support intended.

Please note that the emulator took the decoder design and revised the validation of instructions a lot from **Dynarmic**. License will be added consequencely, or immediately under strict requests.

The emulator does mostly direct instruction translation, with managing register allocation only for GPR registers and directly use the VFP/NEON register banks with read/write tracking.

## Profiling A32 execution with Dynarmic

The meter is disabled by default. Set the environment before starting the emulator. Use a fresh path per run because the files are opened for append and process IDs may repeat after restart.

```sh
export EKA2L1_ARM_PROFILE="$PWD/instructions.csv"
export EKA2L1_ARM_UID=0xe23d5408
export EKA2L1_ARM_SAMPLE=1
export EKA2L1_ARM_MARK='melonDS mark f='
```

Only the profile path is required. The UID filters guest processes. Without a marker prefix each successful EGL window swap produces a set of rows. To measure logical frames independently of presentation, print the prefix and a decimal frame number with RDebug, including a marker just before the first measured frame. The counter for the current SVC block is charged when its callback returns, so its slots are visible at the following marker.

Each row holds cumulative counters for one guest thread. Group by PID, frame and TID, difference successive samples, and sum thread deltas for the process. The presenting TID, wall clock, host emulation thread CPU time and host process CPU time are repeated on each thread row. Take their deltas once per interval. Unsupported native CPU clocks read as zero. Wall time minus emulation thread CPU time includes descheduling. Process CPU time includes other emulator threads and can exceed wall time.

With the default one-tick instruction cost, `slots` includes failed predicates, SVC and the instructions handled by interpreter fallback. The `fallback` column gives a subset. Do not add it again. `quanta` counts guest thread dispatches. The meter leaves scheduler charging alone. These values measure guest ARM32 work. They give neither host instruction counts nor hardware cycles.

With sampling enabled, the companion `.pcs` file records PC at budget exhaustion and the upcoming marker number. Expect bias toward translated block boundaries. Match the exact ELF and use `code_base` and `code_size` to relocate addresses in the main executable. Runtime-generated code must be attributed separately. The CPU tests tagged `[meter]` cover conditional execution, loops, stepping, early return, SVC and fallback.

On AArch64 hosts you can also set `EKA2L1_ARM_BLOCKS=9601:12600` with the profile path and frame marker above. Emit markers at 9600 and 12600 to bracket the inclusive interval. Use a single process per interval. Dynarmic counts visits at each tick debit, including the separate failed-predicate path. This mode adds instructions to translated code and writes a histogram to `.blocks` at the closing marker. Disable it for timing runs.

For each PID and interval, the row with zero ticks contains the independent process-wide AddTicks delta in the hits column. Check that this value equals the sum of hits times ticks across the remaining rows. The PC is the block start. With the default tick cost each ARM slot advances by four bytes. Attribute Thumb blocks to their start unless you can recover all instruction widths. Generated code can reuse addresses, so only whole-arena totals are meaningful without a code lifetime trace.

Run `EKA2L1_ARM_BLOCKS=1:10 ./ekatests '[cpu][meter]'` to exercise the counters, including switching the gate on and off without recompilation.

For local sampling on AArch64, set `EKA2L1_ARM_MAP` to a new private file before starting a single emulator. Each translation appends its hexadecimal host start address, decimal byte length and hexadecimal A32 descriptor. The low 32 bits give the guest PC and bit 32 selects Thumb. The map works independently of the counters and adds no instructions to a translated block. It includes translations across processes. Keep captures private. Use a separate run for throughput, since writing the map costs time. Code cache resets reuse host addresses. Reject samples with overlapping translations during the capture if the sampling tool provides no timestamps.

Set `EKA2L1_ARM_MAP_CODE=lo-hi` (hexadecimal guest addresses) together with the map to append two more fields for translations that start in that range: the first 24 guest words and the emitted host bytes, both in hex. Disassemble the host bytes as AArch64 to see what a hot guest sequence costs. The file grows quickly, so restrict the range to the code of interest.

## Finding accesses that fault on ARM11 hardware

Dynarmic accepts unaligned `LDM`, `STM`, `LDRD` and VFP transfers, which raise an alignment fault (KERN-EXEC 3) on a phone. Start the host with `EKA2L1_ARM_STRICT=1` to route every guest access through the callbacks and print an `ARMSTRICT` line to stderr, once per block and access kind, for:

- unaligned halfword, word and doubleword accesses
- accesses below 0x1000
- writes to a code segment
- undefined or unpredictable instructions, with the architecture limited to ARMv6K

`block` is the start of the translated block. `LDR` and `STR` are reported too, although hardware may allow them unaligned. Execution continues after a report, except that undefined and unpredictable instructions take the normal exception path. This mode is several times slower.

## Dynarmic A32 translation notes

The kernel reports the text of every code segment loaded in the current process as read-only memory (`kernel_system::is_read_only_code`), so Dynarmic folds immediate-address reads from it at translation time. ARMv6 code without MOVW/MOVT loads most constants from literal pools, and each such read would otherwise walk the page table. The ranges are rebuilt after any code segment attach, detach or destruction. Every folded read is also registered as its own block range, so invalidating that memory retires the block. Code chunks created by the guest (for example a JIT arena) are never folded, because a program may keep mutable data there and read it without an instruction memory barrier.

ARM `B<cond>` ends its block with a two-way `If` terminal, as Thumb `B<cond>` already did. The generic path ended the block before the branch and translated the branch as a separate one-instruction conditional block.

A predicated ARM data-processing instruction that sets no flags, does not write PC and is neither a multiply, an extra load/store nor in the MRS/MSR/MOVW/MOVT space stays in the current block: its result is computed unconditionally and written back through a conditional select (`IREmitter::register_predicate`). Loads, stores, flag setters and PC writes keep the generic conditional-block path. Each block boundary flushes guest registers and flags to the JIT state, so this mainly removes short conditional blocks from compiler-generated and runtime-generated ARMv6 code.

On the melonDS full-flow replay (opening, first battle, town) these three changes together raised the desktop average from 77 to 91 FPS. The `If` terminal and inline predication account for nearly all of it. Literal folding adds about 1%.
