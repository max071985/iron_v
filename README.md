# Iron V: Bare-Metal RISC-V Operating System for ESP32-C6

Iron V is a freestanding bare-metal C11 and GNU Assembly operating system and runtime built for the Espressif ESP32-C6 RISC-V microcontroller. It uses neither ESP-IDF nor a third-party RTOS kernel (the Wi-Fi and PHY layers are Espressif's closed static libraries) and implements direct hardware control over memory, interrupt dispatching, watchdog supervision, coroutine scheduling, and wireless transceivers.

The runtime is designed for continuous operation: its own code uses static memory pools and no heap (the Wi-Fi library gets a static 60 KB heap of its own). It has a lock-free Single-Producer Single-Consumer (SPSC) Deferred Procedure Call (DPC) engine, and a dual-console command shell accessible over both hardware UART0 and native USB-Serial-JTAG.

---

## Hardware Platform

The runtime targets the official ESP32-C6-DevKitC-1 development board:

- **SoC:** Espressif ESP32-C6 (QFN40, revision v0.0)
- **High-Performance (HP) Core:** Single-core 32-bit RISC-V RV32IMAC operating at 160 MHz (clocked from a 480 MHz PLL)
- **Low-Power (LP) Core:** 32-bit RISC-V coprocessor operating at 20 MHz with 16 KB LP SRAM
- **Memory Architecture:**
  - 512 KB internal HP SRAM, one region shared by code, constants, data, `.bss` and the main stack (`ld/link.ld`). No memory protection is configured: the ELF's segments separate code from data, the hardware does not enforce it
  - 16 KB Low-Power RTC SRAM
- **External Storage:** 8 MB SPI NOR Flash (DIO at 80 MHz) mapped via hardware cache
- **Console & Communication:**
  - On-chip native USB-Serial-JTAG (CDC-ACM)
  - Hardware UART0 (GPIO 16 TX, GPIO 17 RX)
- **Wireless Capabilities:**
  - 2.4 GHz Wi-Fi 6 (802.11ax)
  - Bluetooth 5 (LE) (radio present on the SoC; not used by Iron V)
  - IEEE 802.15.4 (radio driver in the dev build only; no Zigbee or Thread stack)

Drivers: GPIO, GDMA, UART, USB serial, timers and the on-board RGB LED. I2C, SPI, ADC and PWM have only register
headers (`src/regs/`), no driver. Light and deep sleep are not implemented (`power mode` only records the mode).

---

## Directory Topology

```
iron-v/
├── Makefile                                     # Build, test, flash, and serial monitor automation
├── README.md                                    # Project documentation
├── ld/                                          # Linker scripts
│   ├── link.ld                                  # Linker script
│   └── rom/                                     # Espressif ROM symbol table linker scripts
├── lp_core/                                     # Low-Power coprocessor firmware
│   ├── main.c                                   # LP core entry and firmware logic
│   └── link.ld                                  # LP core memory map
├── libs/                                        # Vendor static libraries
│   └── esp32c6/                                 # Static wireless and PHY libraries
├── profiles/                                    # Build profiles: modules and memory sizes per image
│   ├── light.config                             # Production light (default `make`)
│   └── dev.config                               # Test build: every module + developer tools (do-test)
├── scripts/                                     # Build generators
│   ├── gen_config.py                            # Profile + .config -> config_gen.h / config.mk
│   ├── gen_web.py                               # Page -> minified, gzip-compressed C array
│   ├── find_port.py                             # Windows: serial port detection for flash/monitor
│   ├── setup_windows.ps1                        # Windows: tool check / install
│   └── gen_headers.py                           # SVD-to-C header generation utility
├── tools/bridge/                                # Optional: Mosquitto + Home Assistant (+ Google) bridge
├── src/modules/                                 # Optional modules, one directory each (module.mk)
│   ├── light/                                   # RGB LED light, its page at / and REST v1 /api/v1/light
│   ├── mqtt/                                    # MQTT client + Home Assistant discovery (README.md)
│   ├── ieee802154/                              # 802.15.4 transceiver driver (dev only)
│   └── dev/                                     # do-test, speed test, soak, diagnostic routes
├── src/                                         # The core: kernel, drivers, Wi-Fi, IP stack, HTTP, shell
│   ├── crt0.S                                   # Reset vector, CSR initialization, and C runtime boot
│   ├── trap_entry.S / trap.c                    # Machine-mode trap entry, exception decoding, panic dump
│   ├── main.c                                   # Kernel initialization and main loop
│   ├── clock.c                                  # System clock configuration (160 MHz CPU, 40 MHz APB)
│   ├── wdt.c                                    # Watchdog supervisor (TIMG0; SWD and RTC watchdog off at boot)
│   ├── console.c / uart.c / usb_serial.c        # Dual multiplexed console (UART0 & USB CDC-ACM)
│   ├── arena.c / arena.h                        # Static memory allocator and linear scratchpad
│   ├── dpc.c / dpc.h                            # Lock-free SPSC deferred procedure call ring buffer
│   ├── interrupt.c / systimer.c / timer.c       # Interrupt matrix, high-res SYSTIMER, and periodic timer
│   ├── task.c / task_switch.S                   # Cooperative coroutine task engine
│   ├── pmp.c / power.c / lp_core.c              # PMP/APM drivers (no protection set up), power mode (no sleep), LP mailbox
│   ├── gpio.c / gdma.c                          # GPIO Matrix routing and multi-channel GDMA engine
│   ├── module.c / module.h                      # Module registry (init, routes, tick, events, commands)
│   ├── modem.c / wifi.c                         # Modem clocks, Wi-Fi (Espressif blob glue)
│   ├── net.c / tcp.c                            # Lightweight TCP/IP stack (IPv4, ARP, ICMP, UDP, TCP)
│   ├── wifi_os_adapter.c                        # Freestanding OSAL for vendor Wi-Fi binary blobs
│   ├── wifi_regulatory.c / wifi_regulatory.h    # Native 2.4 GHz regulatory rules and country mapping
│   ├── wifi_ftm_cal.c / wifi_ftm_cal.h          # Native 802.11mc FTM timing calibration parameters
│   ├── wifi_phy_data.c / wifi_phy_data.h        # Native canonical 128-byte PHY initialization parameters
│   ├── wifi_vendor_types.h                      # Unified Wi-Fi binary blob types and OSAL dispatch
│   └── regs/                                    # Register definition headers
└── tests/                                       # Host unit testing and static analysis
    ├── README.md                                # Test suite overview
    ├── test_freestanding.c                      # Host C unit test harness (466+ assertions)
    └── test_runner.py                           # Automated test runner and static ELF analysis
```

---

## Requirements & Prerequisites

### Toolchain

1. **RISC-V Bare-Metal GCC Toolchain:**
   - `riscv64-unknown-elf-gcc`, `riscv64-elf-gcc` or `riscv-none-elf-gcc` (xPack) with `rv32imac` multilib support.
   - The Makefile picks the first one on `PATH`; override with `CROSS_COMPILE=<prefix>`.
2. **Python 3 & esptool:**
   - Python v3.8+ (`python3` or `python`; override with `PYTHON=`)
   - `esptool` (v4.x or v5.x, as `esptool`, `esptool.py` or the Python module)
3. **Host Build Tools:**
   - GNU `make` (v4.3+)
   - Host `gcc` (for running native host unit tests)
   - Linux: `picocom` for `make monitor`

### Ubuntu / Debian Installation

```bash
# Install compiler and build utilities
sudo apt update
sudo apt install -y gcc-riscv64-unknown-elf gcc make python3 picocom

# Install esptool for flashing (or: pipx install esptool)
sudo apt install -y esptool

# Grant user permissions for serial access
sudo usermod -aG dialout,uucp $USER
```

### Windows Installation

Native Windows (no WSL) uses the same Makefile and targets. It needs
[Git for Windows](https://git-scm.com/download/win) (its `sh` and core utilities run the recipes),
GNU Make 4.3+, a MinGW-w64 GCC for the host tests, the xPack RISC-V GCC, Python, `esptool` and `pyserial`.

```powershell
# Check the tools and print the install command for each missing one
powershell -ExecutionPolicy Bypass -File scripts\setup_windows.ps1

# Install the missing ones (winget, pip --user, xPack RISC-V GCC with SHA-256 verification)
powershell -ExecutionPolicy Bypass -File scripts\setup_windows.ps1 -Install
```
The script does not edit `PATH` for the xPack toolchain: add the `bin` directory it prints, then open a
new terminal. `make` can be run from PowerShell, `cmd` or Git Bash.

- **Build and test:** `make`, `make PROFILE=dev`, `make -j8 test` (as below).
- **Flash:** `make flash` finds the board (native USB `303A:1001`, else a CP210x/CH340/FTDI bridge) with
  `pyserial`; or name it: `make flash PORT=COM7`.
- **Monitor:** `make monitor` (or `PORT=COM7`) runs `pyserial` miniterm with DTR and RTS deasserted, so
  the board is not reset. Exit with `Ctrl+]`. Use Windows Terminal, PowerShell or `cmd`: the Git Bash
  (mintty) window may not pass keystrokes through.

---

## Building, Flashing, and Running

All lifecycle steps are managed through GNU Make:

### 1. Compile Firmware
Iron-V is one core plus modules chosen per application. A build profile
(`profiles/<name>.config`) selects the modules and sizes the memory; the untracked `.config`
(see `config.example`) adds device settings and, with `MODULES_ADD`, extra modules.
```bash
# Clean existing binaries
make clean

# Production light image (default profile): build/light/firmware.bin
make all

# Test build with every module and the developer tools (do-test): build/dev/firmware.bin
make PROFILE=dev

# Every profile
make profiles
```
All outputs go to `build/<profile>/` (`build/host/` and `build/host-asan/` for host tests); `make clean` removes `build/`.
A module that a profile does not select is not compiled or linked. Header, linker-script and
profile edits trigger the right rebuilds (`-MMD -MP` dependency tracking).

### 2. Run Test Suites
Neither target needs connected hardware:
```bash
# Host C unit tests of the core and every module (native gcc only, no RISC-V toolchain needed)
make host-test

# The same under AddressSanitizer and UBSan (Linux), built in build/host-asan/
make host-test-asan

# host-test, then every profile built and its ELF/BIN checked (modules linked, budgets)
make test
```

### 3. Flash to Target
Connect the ESP32-C6 board via USB and run:
```bash
# Automatically detects /dev/ttyACM0 or /dev/ttyUSB0, on Windows the COM port (PROFILE=dev for the test build)
make flash

# Or specify a port manually:
make flash PORT=/dev/ttyACM0    # Windows: PORT=COM7
```

### 4. Interactive Console
Open a serial terminal connected to the interactive shell at 115200 baud:
```bash
make monitor
```

### 5. Wi-Fi Setup and the Web API
A board without Wi-Fi credentials opens the access point `IronV-AP`; join it and open `http://192.168.1.1/setup`.
On a provisioned board, hold the BOOT button (long press) to open it again. On the serial console,
`prov set <ssid> <pass>` does the same without it; put a name or passphrase with spaces in double quotes.

> **The setup access point is open (no password) and the page is plain HTTP**, so the passphrase of your home
> network crosses the air unencrypted while you save it. Run setup when nobody untrusted is in radio range.

- `GET /api/wifi/scan` lists the networks of the last scan; `POST` starts a new one (at most one per 10 s).
- `POST /api/wifi/configure` is accepted from the setup access point only (403 otherwise). The passphrase is 8 to
  63 characters. If the new network cannot be joined, the previous
  credentials come back (they are held in RAM: a power cut during that first join leaves the new ones saved).
- The API has no login: anyone on the same network can use it. It sends no CORS headers, refuses requests from
  other web origins, and `/api/` answers only when `Host` is the board's address, `iron-v` or `iron-v.local`
  (or is absent). A name your router gives the board, such as `iron-v.lan`, is refused (`forbidden_host`).
  On the setup access point, `/` and `/setup` asked for under any other name redirect to the board's address.
- A request must be complete within 10 seconds, and a POST body is at most 255 bytes (413). Two requests can be
  assembled at a time; an incomplete one older than 2 seconds gives way to a new client.

### 6. Settings in flash
Settings are kept at `0x790000` and survive `make flash` upgrades. A downgrade is not supported in full: older
firmware may find no settings or old ones, so Wi-Fi may have to be set up again, and a later upgrade can bring back
the settings saved before the downgrade. `make erase_flash` removes everything.

To spare the flash, a few changes are saved at once and further ones about once a minute (the last value wins;
a change not yet saved is lost on a power cut). Erasing the old copies of a replaced password can take up to
6 hours when passwords were changed several times in a row. Console commands save at once.

### 7. Updates
Firmware is updated over USB or UART with `make flash`. There is no network update. The `ota` commands manage
the records of a two-slot layout, but the ROM always boots slot 0, so `ota switch` does not start the second slot.

---

## Writing a module

An application is a module in `src/modules/<name>/` (lowercase letters, digits and `_`); `light` is a complete
example. The core finds modules through linker tables, so none of its files change.

1. `module.mk`: `MODULE_SRCS_<name> := <sources with their paths>` and `MODULE_REQUIRES_<name> := <modules it needs>`
   (may be empty). Sources that cannot be host-compiled also go in `MODULE_TARGET_ONLY_<name>`.
2. Describe it with `MODULE_DEFINE` (`src/module.h`). All hooks are optional:

   ```c
   MODULE_DEFINE(s_fan_module, { .name = "fan", .order = 40U,     /* lower starts first */
                                 .init = fan_init, .routes = fan_routes, .tick = fan_tick });
   ```
3. Console command (`src/shell.h`), `help` lists its help line:

   ```c
   SHELL_COMMAND_DEFINE(s_fan_cmd, { .name = "fan", .help = "fan [on|off] - Fan", .run = fan_shell });
   ```
4. HTTP routes, registered in the `routes` hook: `http_route_register("/api/v1/fan", HTTP_METHOD_POST, fan_post);`
   The handler's first argument is the query string, or a POST's body; it writes the reply into the second.
5. Select it with `MODULES_ADD=fan` in `.config`, or in a profile of your own: copy `profiles/light.config`, set
   `MODULES`, and build with `make PROFILE=<file name>`. `.config` accepts only the keys in `config.example`, so
   a module's own settings go in NVS (`src/nvs.h`; a key ending in `_pass` is treated as a password).

Rules:
- `tick` runs on the main loop and must not block: no busy waits. The watchdog resets a stuck loop.
- Route handlers can run on the Wi-Fi task's 8 KB stack: keep large buffers `static`.
- There is no heap for modules: use static memory.
- `make host-test` compiles every module with the host `gcc`: put register and RISC-V code under
  `#if defined(__riscv)` or in a target-only source.
- A TCP client (`tcp_connect()`) on an address not yet in the ARP table loses its first SYN and waits for the
  retry; `mqtt.c` shows how to resolve ARP first.

Limits: 16 modules; 28 HTTP routes, the core's included; a POST body of 255 bytes; 32 settings in all, keys of
up to 31 characters and values of up to 64 bytes (strings 63 characters).

---

## Credits & Attribution

- **[georgik/esp32-c6-swift-baremetal](https://github.com/georgik/esp32-c6-swift-baremetal)**: Reference implementation for bare-metal ESP32-C6 initialization, linker memory layouts, and ROM direct multi-segment image creation.
- **[pdlsurya/esp32-riscv-bare-metal-sdk](https://github.com/pdlsurya/esp32-riscv-bare-metal-sdk)**: Reference architecture for freestanding RISC-V startup sequences, assembly vector tables, and bare-metal hardware driver design.
- **[Espressif Systems](https://www.espressif.com/)**:
  - ESP32-C6 Technical Reference Manual, CMSIS-SVD peripheral maps, ROM linker mappings, and vendor static Wi-Fi/PHY closed-source libraries (`libnet80211.a`, `libpp.a`, `libphy.a`, `libcore.a`).
  - Portions of the Wi-Fi subsystem design choices—specifically the 802.11 regulatory channel rules and EIRP power constraints (`src/wifi_regulatory.c`), Fine Timing Measurement (FTM) calibration tables (`src/wifi_ftm_cal.c`), canonical 128-byte PHY initialization parameters (`src/wifi_phy_data.c`), and OSAL structure layouts (`src/wifi_vendor_types.h`)—are adapted from the [ESP-IDF](https://github.com/espressif/esp-idf) framework (Copyright (c) Espressif Systems (Shanghai) PTE LTD), licensed under the **Apache License, Version 2.0**.