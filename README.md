# BAVA Protocol (v2.2.0)

Static-memory ANSI C99 framing and write-validation library (zero heap allocation) for two-node UART links. BAVA validates every incoming frame and every write it carries—via COBS framing, CRC-16/CCITT-FALSE, and a registered variable dictionary—before touching application memory.

Rather than introducing a custom wire format, BAVA integrates Consistent Overhead Byte Stuffing (COBS), CRC-16/CCITT-FALSE, and an ID-to-pointer permission table into a deterministic, fail-closed commit gate across five sequential validation stages, built with strict `-std=c99 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow` discipline.

[![Espressif Component Registry](https://img.shields.io/badge/Espressif-Component%20Registry-E7352C.svg)](https://components.espressif.com/components/nishanthraj707/bava)
[![Arduino Library Reference](https://img.shields.io/badge/Arduino-Library%20Reference-00979D.svg)](https://www.arduino.cc/reference/en/libraries/bava-protocol/)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![Standard: C99](https://img.shields.io/badge/Standard-C99-blue.svg)](https://en.wikipedia.org/wiki/C99)

---

## Contents

1. [Overview](#overview)
2. [What's New in v2.2.0](#whats-new-in-v220)
3. [When to Use / When Not to Use](#when-to-use--when-not-to-use)
4. [The Five Validation Gates](#the-five-validation-gates)
5. [Core Invariants](#core-invariants)
6. [Scope & Explicit Non-Goals](#scope--explicit-non-goals)
7. [Hardware Verification](#hardware-verification)
8. [Specifications & Configuration Macros](#specifications--configuration-macros)
9. [Installation](#installation)
10. [Quick Start](#quick-start)
11. [Public API](#public-api)
12. [Wire Format](#wire-format)
13. [Protocol Behavior](#protocol-behavior)
14. [Platform Support & Concurrency Matrix](#platform-support--concurrency-matrix)
15. [Thread Safety Rules & Known Limitations](#thread-safety-rules--known-limitations)
16. [Building & Testing](#building--testing)
17. [Examples](#examples)
18. [Directory Structure](#directory-structure)
19. [License](#license)

---

## Overview

BAVA binds an 8-bit identifier to an application variable in RAM. A node writes a registered variable to its peer, or requests the peer's value, over any byte-oriented serial transport.

Unlike raw framing scripts or unvalidated serial parsers, BAVA operates as a corruption-rejecting commit gate: incoming byte streams are parsed on-the-fly and checked through structural and dictionary validations. A validated payload is committed to its destination via an atomic memory copy inside a platform critical section only when all gates pass.

Design properties:

- **Static memory (zero-heap).** All state, dictionary tables, and transmit buffers are statically allocated inside `bava_handle_t`. The library performs zero dynamic memory allocation (`malloc`, `calloc`, or `free`).
- **Fail-closed dictionary commit.** Each identifier maps to a pointer, size, and permission mask (`BAVA_PERM_READ_ONLY` vs. `BAVA_PERM_READ_WRITE`). Writes targeting unregistered IDs, mismatched payload lengths, or read-only variables are rejected before modifying target memory.
- **COBS framing.** Frames are delimited by `0x00` and encoded with Consistent Overhead Byte Stuffing. Wire encoding overhead is fixed at 2 bytes (one COBS code byte plus the delimiter) for all payloads of 32 bytes or less, regardless of payload byte contents.
- **Delimiter resynchronization.** If an in-flight byte is corrupted, truncated, or dropped, the parser safely discards data until the next `0x00` delimiter and re-arms cleanly for subsequent frames.
- **Streaming non-blocking parser.** `bava_process_byte()` accepts one byte per call without blocking, making it suitable for direct execution from UART RX interrupts or DMA/FIFO poll loops.
- **Deterministic transaction state.** `bava_tick()` expires unacknowledged transactions and releases the hardware transmit lock without blocking.

---

## What's New in v2.2.0

- **Strict ANSI C99 Conformance:** Removed C11 `<stdatomic.h>` and C++ `<atomic>` dependencies across all targets (including unused headers on Zephyr); builds cleanly with `-std=c99 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow`.
- **Zero-Heap Locking Refactor:** Removed dynamic `osMutexNew(..., NULL, 0U)` usage; bare-metal, Arduino, and generic STM32/ARM targets use a static non-blocking `volatile bool tx_lock` try-lock guarded by `BAVA_CRITICAL_ENTER` / `BAVA_CRITICAL_EXIT`.
- **Gate 5 & Concurrency Hardening:**
  - Masked lower-nibble permission checks in `bava_internal_update()` (`BAVA_PERM_MASK`) and explicit access/type nibble validation in `bava_register_var()` (inside critical section) prevent typed `BAVA_PERM_READ_ONLY` variables from bypassing Gate 5 and fail closed on invalid flags.
  - `is_waiting_ack` is rechecked *inside* `bava_tx_lock()` and critical section, with bounded RTOS mutex waits (`BAVA_TX_LOCK_TIMEOUT_MS`), `NULL`-safe public entry points and lock/critical macros, and atomic critical-section TX payload snapshots directly into `tx_buffer[3]` (zero extra stack buffer).
  - Single-CS check-and-reset in `bava_check_rx_timeout()` and `bava_tick()`; strict `bool matched` gating for `BAVA_WRITE_ACK` and `BAVA_READ_RESP` using `(waiting_ack_cmd | 0x80U) == rx_cmd` with unified `bava_rx_reset_to_overhead()` reset and `gate5_*` + `error_callback` reporting on failed `READ_RESP` and empty (`len == 0`) `WRITE_ACK`.
- **COBS, Frame Sizing & Clean Diagnostics:**
  - Added `is_cobs_distance_255` continuation block decoding for payloads exceeding `248` bytes (up to `255` bytes) plus delimiter-time `cobs_distance == 1U` enforcement (`gate2_cobs`).
  - Corrected `BAVA_RAW_FRAME_MAX_SIZE` to `BAVA_MAX_PAYLOAD + 5U`, enforced compile-time bounds `1 <= BAVA_MAX_PAYLOAD <= 255` and `1 <= BAVA_MAX_VARIABLES <= 255`, and added `BAVA_EXCEEDS_MAX_PAYLOAD()` to stay warning-free under `-Werror=type-limits` at max payload `255`.
  - Early `tx_callback == NULL` guard returns `BAVA_STATUS_ERR_NO_CALLBACK` (`0x05`); `bava_send_read()` checks local variable registration before transmitting.
- **Wire Fidelity:** `BAVA_TYPE_RAW` remains strictly byte-exact (no blanket whole-buffer endianness reversal); `BAVA_TYPE_U16` and `BAVA_TYPE_U32` provide opt-in network byte-order conversion.

---

## When to Use / When Not to Use

- **Use BAVA** for two-board UART control links where a corrupted or invalid write mutates real state (motor setpoints, relays, configuration registers) and you need pure C99 with zero heap allocation.
- **Use BAVA** when writes need compile-time ID registration, exact payload-size checks, and `BAVA_PERM_READ_ONLY` enforcement at the commit gate.
- **Skip BAVA** if you only need minimum-latency telemetry streaming without write permissions (Plain COBS + CRC-16 or `SerialTransfer` yields lower RTT and CPU cost).
- **Skip BAVA** if you need multi-node bus routing, payloads larger than `255` bytes (`32` bytes by default), automatic retransmissions, or cryptographic authentication.

---

## The Five Validation Gates

Every incoming frame must sequentially pass five validation gates before any write is committed to application memory:

| Gate | Check Name | Validation Criteria | Rejection Behavior |
| :---: | :--- | :--- | :--- |
| **Gate 1** | **Frame Bound** | Checks that accumulated frame size is within `[min_frame_size, BAVA_COBS_FRAME_MAX_SIZE]`. | Rejects empty frames and frames exceeding static buffer ceiling; resets parser state to wait for `0x00`. |
| **Gate 2** | **COBS Structure** | Verifies on-the-fly COBS code byte distance and boundary containment against the delimiter. | Rejects frames where a COBS code byte points past the received delimiter boundary; discards corrupt frame. |
| **Gate 3** | **Header Sanity** | Validates command byte (`READ`, `WRITE`, `READ_RESP`, `WRITE_ACK`) and declared length (`LEN <= BAVA_MAX_PAYLOAD`). | Rejects unknown commands and payload lengths inconsistent with the decoded frame size. |
| **Gate 4** | **Integrity** | Verifies CRC-16/CCITT-FALSE (`0x1021`, init `0xFFFF`) across CMD, ID, LEN, and PAYLOAD bytes. | Rejects frames with bit errors or byte corruptions; zero application memory is modified. |
| **Gate 5** | **Dictionary & Commit Gate** | Verifies registered ID exists, payload size exactly matches variable size, and `BAVA_PERM_READ_WRITE` is permitted. | Rejects unregistered IDs (`ERR_NOT_FOUND`), read-only writes (`ERR_RO`), or size mismatches (`ERR_SIZE`). On pass, executes atomic copy in critical section. |

---

## Core Invariants

The protocol implementation enforces five operational invariants:

- **I1 (Fail-Closed Commit):** No byte is written to a registered application variable until all five validation gates pass.
- **I2 (Commit-Before-ACK):** An acknowledgment (`BAVA_STATUS_OK`) is queued only after the variable has been safely committed to memory.
- **I3 (Side-Effect-Free Rejection):** Any frame failing a gate modifies no application state and invokes the user error callback with the corresponding status code.
- **I4 (Static & Bounded Footprint):** All buffers, state trackers, and dictionary slots are statically allocated within `bava_handle_t` (`0` heap allocations; `688 B` static RAM on `ESP_PLATFORM` with `BAVA_MAX_PAYLOAD=32`).
- **I5 (Delimiter Resynchronization):** Following any wire-level corruption or framing error, the parser resumes cleanly at the next `0x00` frame delimiter.

---

## Scope & Explicit Non-Goals

- Point-to-point full-duplex UART links connecting two cooperating microcontroller nodes.
- Static dictionary ceiling of `32` registered variables by default (`BAVA_MAX_VARIABLES`, configurable `1..255`) and `32`-byte default maximum payload (`BAVA_MAX_PAYLOAD`, configurable `1..255`).
- Single outstanding transaction lock (`is_waiting_ack`); no pipelining, congestion control, or automatic retransmission.
- No multi-node bus arbitration, encryption, message authentication, or safety-standard certification.

---

## Hardware Verification

Measured on ESP32 DevKit V1 (`240 MHz`) -> ESP8266 (`80 MHz`, WiFi disabled) over physical UART at `921,600` baud with `32`-byte payloads across `100,000` syntactic frames (`1,333` wire faults injected across `10` modes, `PRNG_SEED=0xBAFA2026`, `TX_TIMEOUT_MS: 25`, `RX_TIMEOUT_MS: 100`, `WAIT_GUARD_MS: 45`) followed by a `4,000`-frame semantic fault campaign (`RQ2`, `RUN_ID=0x6C227CD7`):

- **Syntactic Integrity (`100,000` frames):** `OK_ACKs: 98,534` == `Committed: 98,534`, `Fault_Injected: 1,333`, `Mode5_Collateral: 133`, `Unexplained_Clean: 0`, `Missing_Seq: 1,466` (`Gaps: 1,333`), `OutOfOrder: 0`, `Dup: 0`, `Lost_ACKs: 0`, `UART_ORE: 0`, `Silent_Corrupt: 0`, `Unmasked_Clean_95%_Bound: 30 ppm` (`3/N_unmasked`).
- **Diagnostic Rejections (`1,362` events):** `CRC16: 277`, `Frame/COBS: 883`, `Len: 202`, `Sem: 0` (`10/10` fault modes rejected, `Unexpected_ACK: 0`).
- **RQ2 Semantic Gate (`4,000` frames):** `NOT_FOUND: 1,000`, `SIZE: 1,000`, `RO: 1,000`, `TIMEOUT: 0`, `OTHER: 0`, `OVERSIZE_DROP: 1,000`, `OVERSIZE_REPLY: 0`, `Sem_Reject: 3,000`, `Len_Reject: 1,000`, `Unauthorized_Commits: 0`, `All_4_RO_Intact: YES`.

### Design-Point Trade-Offs

| Protocol | Design Point | Primary Strength | Measured Trade-Off (This Bench) |
| :--- | :--- | :--- | :--- |
| **SerialTransfer v4.0.0** | Minimal framing, user callbacks | Lowest RTT (`641 µs`) & TX encode cost (`990 cyc`) | No semantic checks (`0/4,000` RQ2 rejects); `298` burst losses and `1` CRC-32-caught corruption observed under this fault harness. |
| **Plain COBS + CRC-16** | Robust framing only | Clean `0x00` delimiter resync, smallest RAM (`240 B`), `709 µs` RTT | No semantic checks (`0/4,000` RQ2 rejects; delivers invalid ID/size/RO writes to application). |
| **BAVA v2.2.0** | Validation-first commit gate | Rejects invalid ID/size/RO writes before commit (`4,000/4,000` RQ2) | `+92 µs` (`+13.0%`) RTT (`801 µs` vs. `709 µs`), `+448 B` static RAM (`688 B` vs. `240 B`), and `7,799` avg TX / `7,199` avg RX cycles vs. Plain COBS + CRC-16. |

### Master Evidence Table

| Metric                                                | BAVA v2.2.0       | Plain COBS + CRC-16 | SerialTransfer v4.0.0 |
| :---------------------------------------------------- | ----------------: | ------------------: | --------------------: |
| Canonical `RUN_ID`                                    | `0x6C227CD7`      | `0x17EB5387`        | `0x8095E7C9`          |
| Round-Trip Wire Size (`32 B` write + `1 B` ACK)       | 47 B              | 45 B                | 41 B                  |
| Static State RAM (`sizeof(handle)`)                   | 688 B             | 240 B               | 560 B                 |
| Syntactic Frames Sent (`Total_Sent`)                  | 100,000           | 100,000             | 100,000               |
| Clean Delivery (`OK_ACKs` / `Committed`)              | 98,534 / 98,534   | 98,534 / 98,534     | 98,222 / 98,223       |
| Wire Faults Injected (`Fault_Injected`)               | 1,333             | 1,333               | 1,333                 |
| Injection Collateral Losses                           | 133               | 133                 | 283                   |
| Unexplained Clean Losses (`Unexplained_Clean`)        | 0                 | 0                   | 298                   |
| Total Clean Loss (`ppm`, exact -> rounded)            | 1,348.0 -> 1,348  | 1,348.0 -> 1,348    | 5,888.5 -> 5,888      |
| Unmasked Clean 95% Bound / Rate (`ppm`)               | <= 30 (3/N)       | <= 30 (3/N)         | 3,029 (obs)           |
| Silent Corruptions (`Silent_Corrupt`)                 | 0                 | 0                   | 1                     |
| Silent Corrupt 95% Bound / Rate (`ppm`)               | <= 2,251 (3/N)    | <= 2,251 (3/N)      | 750 (obs)             |
| RTT Median `p50` across 100 windows (`us`)            | 801               | 709                 | 641                   |
| RTT `p99` median across 100 windows (`us`)            | 820               | 724                 | 654                   |
| Active Goodput (`Act_Bps`, mean)                      | 39,993 B/s        | 45,104 B/s          | 49,951 B/s            |
| Net Goodput (`Net_Bps`, mean)                         | 26,752 B/s        | 29,230 B/s          | 29,821 B/s            |
| ESP32 Pure Encode Cycles (`Pure_Enc_Cyc`, mean)       | 7,799 cyc         | 2,312 cyc           | 990 cyc               |
| ESP8266 RX Decode Cycles (`Min/Avg/Max`)              | 7,157/7,199/8,392 | 2,089/2,095/2,966   | 13,001/13,058/16,352  |
| Heap Delta Across 100 Windows (`Heap_Delta`)          | 0 B               | 0 B                 | 0 B                   |
| RQ2 Unauthorized / Unfiltered Accepts (`4,000` tests) | 0 / 4,000         | 4,000 / 4,000       | 4,000 / 4,000         |
| RQ2 Semantic Rejects (`Sem + Len`)                    | 4,000             | 0                   | 0                     |

### Resource & Performance Comparison (`v2.1.0` vs. `v2.2.0`)

| Metric | BAVA `v2.1.0` (`0xD674D27B`) | BAVA `v2.2.0` (`0x6C227CD7`) | Delta / Effect |
| :--- | :---: | :---: | :--- |
| `sizeof(bava_handle_t)` | `684 B` | `688 B` | `+4 B` (alignment / critical-section & lock hardening) |
| `Heap_Delta` (`322,532 B` baseline) | `0 B` | `0 B` | Unchanged (`0` heap allocations) |
| Min `Stack_Free_B` (ESP32) | `6,512 B` | `6,592 B` | `+80 B` headroom (`+80 B` more stack free) |
| RTT `p50` / `Avg` across 100 windows | `786` / `785–786 µs` | `799–802` / `799–801 µs` | `~+14–15 µs` (critical-section TX checks & snapshots) |
| `Act_Bps` / `Net_Bps` | `40,672–40,723` / `26,876–27,468` | `39,937–40,037` / `26,548–27,152` | Reflects `~+14–15 µs` TX critical-section RTT overhead |
| ESP32 `Pure_Enc_Cyc` | `6,104–6,155` | `7,763–7,826` | Higher TX CPU from `bava_tx_lock()` + guarded TX snapshot |
| ESP8266 RX Decode (`80 MHz`, Min/Avg/Max) | `7,191 / 7,229 / 8,746` | `7,157 / 7,199 / 8,392` | `-354` max cycles (`Max Byte Cyc: 1,113 -> 1,069`) |

The `+4 B` handle growth and `~14–15 µs` RTT / extra TX encode cycles reflect the added `bava_tx_lock()` and critical-section guards around `is_waiting_ack` and TX payload snapshots, in exchange for strict ANSI C99 compliance, dual-core SMP safety, zero-heap locking, earlier structural `Frame/COBS` rejection (`520 -> 883` events via delimiter-time `cobs_distance == 1U` enforcement), and lower worst-case ESP8266 decode cycles (`-354`).

Notes on the control runs:
- Control `RQ2` accepts (`4,000 / 4,000`) indicate that framing-only libraries pass valid-CRC frames to application code by design without crashing or corrupting the four read-only guard buffers (`All_4_RO_Intact: YES`).
- `SerialTransfer v4.0.0`'s `298` burst losses and `1` CRC-32-caught corruption were observed under this fault harness; `0/1,333` vs. `1/1,333` silent corruptions is not statistically significant (`p = 1.0`).

Reproduction & audit artifacts:
- [`benchmark/README.md`](benchmark/README.md) — reproduction steps and directory overview
- [`benchmark/RUN_INDEX.md`](benchmark/RUN_INDEX.md) — canonical `RUN_ID`s, SHA-256 hashes, and version traceability
- [`benchmark/ENVIRONMENT.md`](benchmark/ENVIRONMENT.md) — exact bench wiring, clocks, timeouts, and toolchains
- [`benchmark/DEVIATION_LOG.md`](benchmark/DEVIATION_LOG.md) — documented capture caveats, mode asymmetry, and rounding notes
- [`benchmark/scripts/parse_logs.py`](benchmark/scripts/parse_logs.py) — standalone verifier and table generator

---

## Specifications & Configuration Macros

| Parameter / Macro | Value / Default |
| :--- | :--- |
| Topology | Point-to-point |
| Framing | COBS (with `0xFF` multi-block continuation), `0x00` delimiter |
| Integrity | CRC-16/CCITT-FALSE, polynomial `0x1021`, initial value `0xFFFF` |
| `BAVA_MAX_VARIABLES` | Dictionary slot capacity. Default `32` (compile-time range `1..255`). |
| Identifier range | `0x00` to `0xFF` (8-bit `uint8_t`, up to `BAVA_MAX_VARIABLES` registered slots) |
| `BAVA_MAX_PAYLOAD` | Max payload length in bytes. Default `32` (compile-time range `1..255`). |
| `BAVA_RAW_FRAME_MAX_SIZE` | `BAVA_MAX_PAYLOAD + 5U` (`CMD` + `ID` + `LEN` + `PAYLOAD` + 2-byte `CRC-16`) |
| `BAVA_COBS_FRAME_MAX_SIZE` | `BAVA_RAW_FRAME_MAX_SIZE + (BAVA_RAW_FRAME_MAX_SIZE / 254U) + 2U` |
| `BAVA_RX_TIMEOUT` | RX partial-frame inactivity timeout. Default `100` ms. |
| `BAVA_TX_TIMEOUT` | Pending ACK / response timeout. Default `100` ms. |
| `BAVA_TX_LOCK_TIMEOUT_MS` | Bounded RTOS TX mutex wait timeout (ESP-IDF / Zephyr). Default `50U` ms. |
| `BAVA_BIG_ENDIAN` / `BAVA_LITTLE_ENDIAN` | Optional explicit target endianness override (auto-detected on GCC/Clang). |
| Dynamic memory | None (`0` heap allocations across init and runtime) |
| Language & warnings | Strict ANSI C99 (`-std=c99 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow`), C++ compatible |
| Wire compatibility | Not wire-compatible with BAVA v1 (added CMD byte, CRC-16, and COBS framing) |

---

## Installation

### ESP-IDF

Published in the [Espressif Component Registry](https://components.espressif.com/components/nishanthraj707/bava):

```bash
idf.py add-dependency "nishanthraj707/bava"
```

### Arduino

Published in the [Arduino Library Manager](https://www.arduino.cc/reference/en/libraries/bava-protocol/). In the Arduino IDE, open **Library Manager** and search for `BAVA Protocol`. Manual installation:

```bash
cd ~/Arduino/libraries
git clone https://github.com/NishanthRaj707/bavaprotocol.git BAVA
```

### Zephyr RTOS

Add the repository as a Zephyr module in `west.yml` or your application `CMakeLists.txt`, then enable it in `prj.conf`:

```properties
CONFIG_SERIAL=y
CONFIG_BAVA_PROTOCOL=y
```

### CMake (STM32, NXP, Linux and other targets)

```cmake
add_subdirectory(bavaprotocol)
target_link_libraries(my_firmware PRIVATE bava)
```

Direct GCC build:

```bash
gcc -Wall -Wextra -Werror -Wstrict-prototypes -Iinclude -c src/*.c
```

---

## Quick Start

The example below is an Arduino sketch. Two boards run the same sketch with TX and RX crossed and a common ground. Each board writes its counter to the peer every 50 ms and receives the peer's counter into the same registered variable.

```c
#include <bava.h>

#define TELEMETRY_VAR_ID  0x01   /* any 8-bit identifier: 0x00 to 0xFF */

static bava_handle_t bava_handle;
static uint8_t       sys_telemetry = 0;
static uint32_t      last_tx_ms    = 0;

/* Transmit callback: BAVA passes the fully framed bytes to the transport. */
static void hardware_uart_tx(const uint8_t *data, uint16_t size)
{
    if (data != NULL && size > 0) {
        Serial.write(data, size);
    }
}

/* Error callback: 0x11 = acknowledgement timeout, 0x12 = invalid payload. */
static void bava_error_handler(uint8_t id, bava_status_t error_code)
{
    (void)id;
    (void)error_code;
}

void setup(void)
{
    Serial.begin(115200);

    bava_init(&bava_handle, hardware_uart_tx);
    bava_set_error_callback(&bava_handle, bava_error_handler);

    if (!bava_register_var(&bava_handle, TELEMETRY_VAR_ID,
                           &sys_telemetry, sizeof(sys_telemetry), BAVA_PERM_READ_WRITE)) {
        /* Registration failed: duplicate ID, size limit exceeded, or dictionary full. */
    }
}

void loop(void)
{
    /* 1. Feed received bytes to the parser (can be called from UART RX ISR). */
    while (Serial.available() > 0) {
        bava_process_byte(&bava_handle, (uint8_t)Serial.read());
    }

    /* 2. Dispatch pending ACKs / read responses and proactive timeouts outside ISR. Required. */
    bava_poll(&bava_handle);

    /* 3. Service acknowledgement timeouts and advance tick. Required. */
    bava_tick(&bava_handle, millis());

    /* 4. Consume a value written by the remote node. */
    if (bava_var_updated(&bava_handle, TELEMETRY_VAR_ID)) {
        bava_var_clear_update_status(&bava_handle, TELEMETRY_VAR_ID);
        /* sys_telemetry now holds the validated remote value. */
    }

    /* 5. Periodic, non-blocking transmission with re-entrancy protection. */
    uint32_t now = millis();
    if (now - last_tx_ms >= 50) {
        last_tx_ms = now;
        sys_telemetry++;
        bava_status_t st = bava_send_write(&bava_handle, TELEMETRY_VAR_ID);
        if (st == BAVA_STATUS_ERR_BUSY) {
            /* Outbound TX deferred: previous transaction is still awaiting an ACK. */
        }
    }
}
```

`bava_tick()` must be called periodically. It expires pending acknowledgements and releases the transmit lock. Without it, a lost acknowledgement leaves the transmitter locked.

For other platforms, replace `Serial.write()` with `uart_write_bytes()` (ESP-IDF) or `uart_poll_out()` in a loop (Zephyr), and replace `millis()` with the platform uptime in milliseconds. All user callbacks (`tx_callback`, `error_callback`) are always invoked **outside** BAVA's internal critical sections. `bava_process_byte()` may be called from a UART RX interrupt or from a dedicated task (if called from an ISR, keep `error_callback` non-blocking/ISR-safe).

---

## Public API

Declared in `include/bava.h`.

### Types and constants

| Name | Description |
| :--- | :--- |
| `bava_handle_t` | Protocol instance. Holds the state machine, dictionary and transmit state. One instance per link. |
| `bava_gate_stats_t` | Per-gate rejection, commit, timeout, and ACK counters retrieved via `bava_get_stats()`. |
| `bava_tx_cb_t` | Transmit callback: `void (*)(const uint8_t *data, uint16_t size)`. |
| `bava_error_cb_t` | Error callback: `void (*)(uint8_t id, bava_status_t error)`. |
| `BAVA_MAX_VARIABLES` | Dictionary capacity (`1..255`). Default `32`. |
| `BAVA_MAX_PAYLOAD` | Maximum payload length in bytes (`1..255`). Default `32`. |
| `BAVA_PERM_*` / `BAVA_TYPE_*` | Access flags (`READ_ONLY`, `READ_WRITE`) OR'd with optional endianness tags (`RAW`, `U16`, `U32`). |

### Functions

| Function | Signature | Description |
| :--- | :--- | :--- |
| `bava_init` | `void bava_init(bava_handle_t *handle, bava_tx_cb_t tx_cb)` | Initializes the handle, resets the receive state machine and registers the transmit callback. |
| `bava_set_error_callback` | `void bava_set_error_callback(bava_handle_t *handle, bava_error_cb_t error_cb)` | Registers the user error callback for protocol exceptions, timeouts, and negative acknowledgements. |
| `bava_register_var` | `bool bava_register_var(bava_handle_t *handle, uint8_t id, void *ptr, uint8_t size, uint8_t permissions)` | Binds an identifier to a variable pointer, size, and permissions (`BAVA_PERM_READ_WRITE` or `BAVA_PERM_READ_ONLY`). Returns `true` on success, `false` on failure. |
| `bava_process_byte` | `void bava_process_byte(bava_handle_t *handle, uint8_t byte)` | Passes one received byte to the parser. Decoupled from transmission; sets pending flags for deferred processing. Safe for UART RX ISR. |
| `bava_poll` | `void bava_poll(bava_handle_t *handle)` | Dispatches pending ACKs, read responses, and proactive RX inactivity timeout checks outside ISR context. Required in main loop. |
| `bava_read_var` | `bool bava_read_var(bava_handle_t *handle, uint8_t id, void *dest_buf, uint8_t size)` | Atomically copies a registered variable into user buffer under an interrupt-disabled critical section, preventing multi-byte data tearing. |
| `bava_tick` | `void bava_tick(bava_handle_t *handle, uint32_t system_tick_ms)` | Advances the timeout logic using a millisecond timestamp. Expires pending acknowledgements and checks proactive timeouts. |
| `bava_send_write` | `bava_status_t bava_send_write(bava_handle_t *handle, uint8_t id)` | Reads the registered variable, builds and COBS-encodes a WRITE frame, and passes it to the transmit callback. Returns `BAVA_STATUS_ERR_BUSY` if waiting for previous ACK. |
| `bava_send_raw_write` | `bava_status_t bava_send_raw_write(bava_handle_t *handle, uint8_t id, const uint8_t *ptr, uint8_t len)` | Sends a WRITE frame for an identifier from a caller-supplied buffer. Returns `BAVA_STATUS_ERR_BUSY` if waiting for previous ACK. |
| `bava_send_read` | `bava_status_t bava_send_read(bava_handle_t *handle, uint8_t id)` | Verifies `id` is registered locally (`ERR_NOT_FOUND` if missing), then sends a READ frame requesting the peer's value. Returns `BAVA_STATUS_ERR_BUSY` if waiting for previous ACK. |
| `bava_var_updated` | `bool bava_var_updated(bava_handle_t *handle, uint8_t id)` | Returns `true` if the variable received validated data from the remote node since the flag was last cleared. |
| `bava_var_clear_update_status` | `void bava_var_clear_update_status(bava_handle_t *handle, uint8_t id)` | Clears the update flag for an identifier. |
| `bava_get_stats` | `void bava_get_stats(const bava_handle_t *handle, bava_gate_stats_t *out_stats)` | Atomically copies per-gate diagnostic counters into `out_stats`. |
| `bava_reset_stats` | `void bava_reset_stats(bava_handle_t *handle)` | Atomically resets all diagnostic counters in `handle->stats` to zero. |

### Status & Error codes (`bava_status_t`)

| Code | Enumeration | Meaning |
| :---: | :--- | :--- |
| `0x00` | `BAVA_STATUS_OK` | Success / OK. |
| `0x01` | `BAVA_STATUS_ERR_RO` | Remote WRITE or READ_RESP rejected because variable is not `BAVA_PERM_READ_WRITE`. |
| `0x02` | `BAVA_STATUS_ERR_SIZE` | Payload length mismatch with registered dictionary variable size (or oversize TX length). |
| `0x03` | `BAVA_STATUS_ERR_NOT_FOUND` | Variable identifier not registered in Object Dictionary (or `handle == NULL`). |
| `0x04` | `BAVA_STATUS_ERR_BUSY` | Outbound request rejected: previous transaction is awaiting ACK or TX lock is busy. |
| `0x05` | `BAVA_STATUS_ERR_NO_CALLBACK` | Transmission aborted cleanly before locking: `tx_callback` is `NULL`. |
| `0x11` | `BAVA_STATUS_ERR_TIMEOUT` | Acknowledgement timeout or RX frame inactivity timeout elapsed. |
| `0x12` | `BAVA_STATUS_ERR_INVALID_PAYLOAD_LENGTH` | Incoming frame payload exceeds `BAVA_MAX_PAYLOAD` or empty (`len == 0`) `WRITE_ACK`. |

---

## Wire Format

### Frame layout

Each frame is assembled in the following decoded form, COBS-encoded, and followed by a `0x00` delimiter.

| Offset | Field | Size | Description |
| :---: | :--- | :---: | :--- |
| 0 | CMD | 1 byte | `0x01` READ, `0x02` WRITE, `0x81` READ_RESP, `0x82` WRITE_ACK |
| 1 | ID | 1 byte | Variable identifier, `0x00` to `0xFF` |
| 2 | LEN | 1 byte | Payload length `N`, `0` to `BAVA_MAX_PAYLOAD` (up to `255`) |
| 3 | PAYLOAD | `N` bytes | Raw bytes (`BAVA_TYPE_RAW`) or big-endian scalar (`BAVA_TYPE_U16`/`U32`) |
| 3 + `N` | CRC_LOW | 1 byte | CRC-16/CCITT-FALSE, low byte |
| 4 + `N` | CRC_HIGH | 1 byte | CRC-16/CCITT-FALSE, high byte |

The CRC is computed over CMD, ID, LEN and PAYLOAD, using polynomial `0x1021` and initial value `0xFFFF`.

On the wire:

```text
COBS( CMD | ID | LEN | PAYLOAD | CRC_LOW | CRC_HIGH )  0x00
```

### Frame size

The decoded frame is `N + 5` bytes. COBS adds one overhead byte for decoded lengths up to 253 bytes (`N <= 248`), one extra `0xFF` continuation code byte if `254+` consecutive non-zero bytes occur (`249 <= N <= 255`), and one `0x00` delimiter byte.

| Quantity | Value |
| :--- | :--- |
| Decoded frame | `N + 5` bytes |
| Encoded frame (COBS) | `N + 6` bytes (single block, `N <= 248`) or `N + 7` (`0xFF` continuation) |
| Wire frame (with `0x00` delimiter) | `N + 7` bytes (up to `248 B` payload) / `<= N + 8` bytes (`249..255 B`) |
| Default max wire frame (`N = 32`) | 39 bytes (`BAVA_COBS_FRAME_MAX_SIZE`) |

The wire size depends only on `N`. It does not depend on the byte values in the payload.

### Receive rules

The receiver accumulates bytes until it sees `0x00`, then decodes and validates the frame. A frame is discarded, and no memory is modified, if any of the following holds:

- The accumulated length exceeds the maximum encoded frame length.
- The COBS structure is invalid (code byte points past the `0x00` delimiter: `cobs_distance != 1U`, counted under `gate2_cobs`).
- `rx_cmd` is invalid, `LEN` exceeds `BAVA_MAX_PAYLOAD`, or `CRC-16` mismatches (`gate3_header` / `gate4_crc`).
- For `WRITE`, the identifier is unregistered, size mismatches, or target is read-only (`gate5_*`).
- For `WRITE_ACK` / `READ_RESP`, the response does not match an active request (`is_waiting_ack && waiting_ack_id == rx_id && (waiting_ack_cmd | 0x80U) == rx_cmd`).

After a discarded frame, the parser resumes with the first byte following the delimiter.

---

## Protocol Behavior

### Commands

| Command | Code | Direction | Behavior |
| :--- | :---: | :--- | :--- |
| READ | `0x01` | Requester to responder | Requests the current value of an identifier. |
| WRITE | `0x02` | Sender to receiver | Carries a value for an identifier. |
| READ_RESP | `0x81` | Responder to requester | Carries the requested value. |
| WRITE_ACK | `0x82` | Receiver to sender | Confirms a WRITE. |

### Transactions

- A WRITE expects a WRITE_ACK. While a transaction is pending, the transmit lock is held. The lock is released when the acknowledgement arrives or when `bava_tick()` detects the timeout, in which case the error callback is invoked with code `0x11`.
- A received WRITE is applied to the registered variable only after the frame passes all receive checks. The variable's update flag is then set.
- The update flag is a boolean. If two writes arrive before the application clears it, the flag does not record that two updates occurred and the variable holds the most recent value.

### Concurrency

The dictionary commit (`memcpy()` plus flag update) executes inside a platform critical section so that an interrupt-context parser and an application-context reader do not observe a partially written value.

---

## Platform Support & Concurrency Matrix

Critical sections (`BAVA_CRITICAL_ENTER` / `BAVA_CRITICAL_EXIT`, overrideable via `#ifndef`) and hardware transmit serialization (`bava_tx_lock` / `bava_tx_unlock`) are implemented without heap allocation per target:

| Platform / Macro | TX Serialization (`bava_tx_lock`) | Critical Section (`BAVA_CRITICAL_ENTER/EXIT`) | Notes |
| :--- | :--- | :--- | :--- |
| **ESP32 (`ESP_PLATFORM`)** | Static `SemaphoreHandle_t` (`StaticSemaphore_t`), bounded by `BAVA_TX_LOCK_TIMEOUT_MS` | `portENTER_CRITICAL_SAFE(&h->rx_mux)` / `portEXIT_CRITICAL_SAFE(&h->rx_mux)` | Dual-core SMP spinlock; `NULL`-safe handle & `tx_mutex` checks |
| **Zephyr RTOS (`__ZEPHYR__`)** | Static `struct k_mutex`, bounded by `K_MSEC(BAVA_TX_LOCK_TIMEOUT_MS)` | `k_spin_lock(&h->rx_lock)` / `k_spin_unlock(&h->rx_lock, key)` | Per-handle spinlock & stack-local key; `NULL`-safe handle check |
| **ARM Cortex-M / STM32** | Non-blocking `volatile bool tx_lock` try-lock | `mrs`/`msr primask` interrupt-mask save & restore | Nest-safe IRQs; returns `ERR_BUSY` immediately when contended |
| **AVR (`__AVR__`)** | Non-blocking `volatile bool tx_lock` try-lock | `SREG` save / `cli()` / `SREG` restore | Nest-safe IRQs; immediate try-lock |
| **Arduino / Bare-Metal (`#else`)** | Non-blocking `volatile bool tx_lock` try-lock | `noInterrupts()`/`interrupts()` (Arduino) or user `enter_critical`/`exit_critical` callbacks | Custom `#ifndef BAVA_CRITICAL_ENTER` / `EXIT` override supported |

**Blocking Mutex vs. Try-Lock Guidance:**
- On **ESP-IDF** and **Zephyr RTOS**, multiple tasks can contend safely on `tx_mutex` with priority inheritance, zero CPU busy-waiting, and a bounded wait (`BAVA_TX_LOCK_TIMEOUT_MS = 50U`).
- On **STM32 (HAL/CMSIS), Arduino, and bare-metal C**, `bava_tx_lock()` is intentionally a non-blocking try-lock returning `BAVA_STATUS_ERR_BUSY` immediately when contended—avoiding RTOS heap allocation (`osMutexNew`) and caller deadlocks.

Transmission uses the callback passed to `bava_init()`, so any byte-oriented transport that preserves byte order can carry BAVA frames.

---

## Thread Safety Rules & Known Limitations

### Thread Safety & Integration Rules
1. **Initialize before use:** Always call `bava_init(&handle, tx_cb)` before any TX, RX, dictionary, or tick call, and register all dictionary variables during startup initialization before starting TX/RX traffic.
2. **RX parser vs. timeout context:** Call `bava_process_byte()` and `bava_poll()`/`bava_tick()` from the **same core/task** (or call `bava_process_byte()` from a single-core UART RX ISR while calling `bava_poll()`/`bava_tick()` on that core). Concurrent cross-core `bava_process_byte()` vs. `bava_check_rx_timeout()` calls are unsupported unless `rx_state` transitions in `switch` are additionally locked.
3. **Timeout tuning:** Set `BAVA_TX_TIMEOUT` and `BAVA_RX_TIMEOUT` above worst-case frame serialization time plus remote `bava_poll()` latency.
4. **`error_callback()` execution rule (`MEDIUM-05`):** BAVA invokes `error_callback` synchronously inside `bava_process_byte()` (outside internal critical sections). Logging or printing in `error_callback` is safe when `bava_process_byte()` runs from a main loop or RTOS task; if `bava_process_byte()` runs inside a **hardware RX ISR**, `error_callback` must be strictly ISR-safe (e.g., set a `volatile` flag or store status—never call blocking `printf`/`Serial.print`/mutexes).

### Known Limitations & Design Trade-Offs

| Area | Limitation / Trade-Off | Mitigation / Guidance |
| :--- | :--- | :--- |
| **Pending replies (`MEDIUM-03`)** | Single scalar slot each for `pending_ack_*` and `pending_read_resp_*` | Sufficient for half-duplex stop-and-wait BAVA peers (`is_waiting_ack`), which never pipeline requests; non-compliant hosts sending back-to-back writes before `bava_poll()` will overwrite the earlier pending reply |
| **Payload cap** | `BAVA_MAX_PAYLOAD` hard-capped at `255` bytes | Matches 1-byte wire `LEN` and keeps `rx_len`/`rx_idx` 8-bit to save static RAM |
| **Generic TX lock** | Bare-metal / Arduino / STM32 use non-blocking `tx_lock` try-lock | Callers receiving `BAVA_STATUS_ERR_BUSY` should retry in a non-blocking state machine |
| **`BAVA_TYPE_RAW` endianness** | Multi-byte `RAW` payloads are transferred byte-exact | Use `BAVA_TYPE_U16`/`U32` for scalar integers, or explicitly serialize `RAW` structs across mixed-endian nodes |
| **Unmatched retry ACKs (`HIGH-09`)** | `BAVA_WRITE_ACK` matches `(waiting_ack_id, waiting_ack_cmd)` with no sequence tag | If Write #1 times out and Write #2 targets the same ID immediately, a delayed Write #1 ACK can confirm Write #2; avoid aggressive same-ID retries faster than worst-case peer RTT |
| **Update flag read-clear window (`MEDIUM-04`)** | `bava_var_updated()` + `bava_var_clear_update_status()` are two separate calls | An RX write arriving between checking and clearing can lose an update notification; poll periodically or synchronize clears with TX stop-and-wait turns |
| **Boot-time registration rule (`var_count`)** | ID lookup loops traverse `variables[0..var_count-1]` without locking before copying data under critical section | Register all variables via `bava_register_var()` during initialization before starting RX/TX traffic |
| **Generic Arduino nested IRQs** | Non-ESP/ARM/AVR `#elif defined(ARDUINO)` branch uses `noInterrupts()`/`interrupts()` | Override `BAVA_CRITICAL_ENTER` / `BAVA_CRITICAL_EXIT` if nested critical sections or ISR re-entry must preserve prior IRQ mask on other Arduino cores |

---

## Building & Testing

Strict ANSI C99 compilation (host verification):

```bash
gcc -std=c99 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes -Iinclude -fsyntax-only src/*.c
```

Standalone runtime & sanitizer verification command (tested across `BAVA_MAX_PAYLOAD` = `32`, `249` (`raw_length == 254` COBS boundary), `250`, and `255`, plus compile-fail guards at `0` and `256`):

```bash
gcc -std=c99 -Wall -Wextra -Werror -Wconversion -Wshadow -fsanitize=address,undefined -Iinclude your_test_harness.c src/*.c -o test_bava && ./test_bava
```

Recommended verification cases:
- Boundary compile builds: `32` (default), `249` (`raw_length == 254`), `250`, `255` pass; `0` and `256` fail with `#error`.
- COBS `0xFF` continuation loopback (`250 B` and `255 B` all-non-zero `0x11` payloads with `gate4_crc == 0`).
- Unsolicited & cross-command `WRITE_ACK`/`READ_RESP` rejection (`crit_depth == 0`, `WAIT_OVERHEAD` reset, clean recovery of subsequent frame).
- Empty `WRITE_ACK` (`len == 0`) and bad `READ_RESP` (`ERR_SIZE`, `ERR_RO`, `ERR_NOT_FOUND`) `gate5_*` + `error_callback` checks.
- `uint32_t` tick wraparound (`0xFFFFFFF0 -> 0x00000060`) for both `bava_check_rx_timeout()` and `bava_tick()`.
- Concurrent / re-entrant `bava_send_write()` while `is_waiting_ack == true` returning `BAVA_STATUS_ERR_BUSY`.

---

## Examples

| Platform | Directory | Demonstrates |
| :--- | :--- | :--- |
| ESP-IDF | [`examples/esp_demo/`](examples/esp_demo/) | FreeRTOS UART RX task, spinlock critical sections, `bava_tick()` with `esp_log_timestamp()`, transmission with `uart_write_bytes()` |
| Zephyr | [`examples/zephyr_demo/`](examples/zephyr_demo/) | `uart_poll_in()` / `uart_poll_out()`, `k_uptime_get_32()`, synchronization of a packed struct |
| Arduino | [`examples/arduino_demo/`](examples/arduino_demo/) | `HardwareSerial`, `millis()`-based non-blocking timing with `bava_tick()` |

---

## Directory Structure

```text
bavaprotocol/
├── CMakeLists.txt        Build configuration (Zephyr, ESP-IDF, bare metal)
├── Kconfig               Zephyr configuration options
├── idf_component.yml     Espressif Component Registry manifest
├── library.json          PlatformIO library manifest
├── library.properties    Arduino Library Manager metadata
├── include/
│   └── bava.h            Public API, types and constants
├── src/
│   ├── bava_crc.c        CRC-16-CCITT
│   ├── bava_dict.c       Object dictionary: registration and updates
│   ├── bava_state.c      COBS decoder, gate pipeline, and state machine
│   └── bava_tx.c         Frame construction and transmission
├── benchmark/
│   ├── logs/             Untouched serial capture logs & SHA256SUMS.txt
│   ├── scripts/          parse_logs.py conservation verifier & table generator
│   └── sketches/         ESP32 sender & ESP8266 receiver test sketches
├── examples/
│   ├── arduino_demo/
│   ├── esp_demo/
│   └── zephyr_demo/
└── LICENSE               GNU General Public License v3
```

---

## License

Licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE).

Use in products that cannot comply with GPL-3.0 requires separate commercial terms. Contact the maintainer through the [repository](https://github.com/NishanthRaj707/bavaprotocol).