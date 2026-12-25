# Iron V Validation & Testing Architecture

## 1. Dual-Tier Testing Model
Iron V enforces a strict separation of concerns between host-side static verification and physical silicon telemetry:

| Validation Tier | Execution Target | Invocations | Purpose & Scope |
| :--- | :--- | :--- | :--- |
| **Tier 1: Host Static & Unit** | Host workstation (x86_64 Linux or Windows) | `make host-test`<br>`make test` | Unit tests of the portable sources (the Makefile's `HOST_SRCS`), compiled natively; with `make test` also the ELF/BIN checks of every profile's image. Code that runs only on the chip is not covered: see below. |
| **Tier 2: Physical Silicon** | ESP32-C6 RISC-V Silicon | `make PROFILE=dev flash && make monitor` -> `do-test` | Executes on-board bare-metal test suite in `src/modules/dev/test.c` (test build only). Performs volatile MMIO reads (`UART0`, `TIMG0`), RAM peek/poke mutations, watchdog control, GDMA descriptor ring transfers, and Wi-Fi baseband telemetry. |

## 2. What a Host Test Is Worth
Simulating hardware (register reads returning fixed values, RAM mutations on a dictionary) creates false
confidence and masks memory corruption, bus faults and cache coherency bugs.
- A host test must run **real artifacts**: the C sources of the firmware, or the built ELF and BIN. A test of a
  copy, a mock or a constant is worth nothing.
- Hardware register behaviour is verified on **physical silicon**, where bus faults (`mcause = 5` or `7`)
  and misalignments actually trap.

## 3. On-Board Validation Procedure

### Host Test Layout
- `make host-test` compiles `tests/test_freestanding.c` with every portable source of the core and of every
  module (the Makefile's `HOST_SRCS`; `tests/host/config_gen.h` selects all modules) using the native
  compiler, into `build/host/test_freestanding`.
- `make host-test-asan` runs the same tests built with AddressSanitizer and UBSan (`build/host-asan/`; Linux,
  MinGW has neither) and stops at the first report. The Linux CI job runs it.
- `tests/host/lp_firmware_image.h` stands in for the generated LP core image so the host build needs no
  RISC-V toolchain; host tests check only the image header fields.
- `make test` then builds every profile and runs `tests/test_runner.py` on each image (ELF/BIN analysis of
  `build/<profile>/firmware.elf` and `.bin`: layout, budgets, the profile's modules linked and no others).

### What the Host Tests Do Not Cover
Peripheral accesses are replaced on the host (mock flash, eFuse and register models in the sources, stubs
in `tests/test_freestanding.c`), and `#if defined(__riscv)` blocks are not compiled, also in files that
are otherwise tested. A passing host test says nothing about that code.

These sources are not in the host build at all (the Makefile's `TARGET_ONLY_SRCS` and `lp_core/`). Only
`do-test` on a board (`make PROFILE=dev flash`) exercises them:

| Sources | What `do-test` checks |
| :--- | :--- |
| `utils.c` | word-address classification |
| `clock.c`, `wdt.c`, `timer.c`, `systimer.c` | clock tree, watchdogs, hardware timer, system timer |
| `trap.c`, `trap_entry.S`, `interrupt.c` | software trap and interrupt routing |
| `task.c`, `task_switch.S` | task creation, context switches, termination |
| `usb_serial.c`, `uart.c`, `console.c` | console backends and their state (the line editor, `line_edit.c`, is host-tested) |
| `flash_rom.c` | through the OTA and NVS tests |
| `sha1_hw.c` | through the PBKDF2 known answer |
| `lp_core/main.c` | LP core boot and mailbox command |
| `modules/dev/test.c` | the suite itself |

No test asserts the behaviour of `panic.c` or `hw_rng.c`; `crt0.S` and `main.c` are exercised only by the
board booting.

### Manual Hardware Validation
1. Connect the ESP32-C6-DevKitC-1 board via USB-C.
2. Flash the test build:
   ```bash
   make PROFILE=dev flash
   ```
3. Open serial telemetry console:
   ```bash
   make monitor
   ```
4. At the `iron_v> ` prompt, run the on-board suite:
   ```text
   iron_v> do-test
   ```

