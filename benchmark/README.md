# BAVA v2.2.0 Reproducible Hardware Benchmark Artifact Bundle

This directory contains the frozen hardware test logs, source sketches, environment specification, deviation log, and single-source-of-truth verification parser for the BAVA v2.2.0 vs. Plain COBS + CRC-16-CCITT vs. SerialTransfer v4.0.0 hardware ablation study (`100,000` syntactic frames + `4,000` semantic `RQ2` frames at `921,600` baud).

## Directory Layout

- [`RUN_INDEX.md`](RUN_INDEX.md) — Canonical log-to-`RUN_ID`, SHA-256 checksum, and version traceability table.
- [`ENVIRONMENT.md`](ENVIRONMENT.md) — Hardware bench wiring, clocks, timeouts, PRNG seed, and toolchains.
- [`DEVIATION_LOG.md`](DEVIATION_LOG.md) — Transparent accounting of raw log anomalies, harness caveats, and metric rounding.
- [`logs/`](logs/) — Byte-for-byte untouched raw serial capture `.txt` logs, `SHA256SUMS.txt`, and `archive/` superseded notes.
- [`sketches/`](sketches/) — Exact ESP32 sender and ESP8266 receiver `.ino` sketches organized by protocol (`bava_v2.2.0/`, `cobs_crc16/`, `serialtransfer_v4.0.0/`).
- [`scripts/parse_logs.py`](scripts/parse_logs.py) — Standard-library Python 3 verifier, conservation checker, and Markdown / LaTeX `booktabs` table generator.

## Quick Verification

Verify raw log integrity inside `benchmark/logs/`:

```bash
cd benchmark/logs
sha256sum -c SHA256SUMS.txt
```

Run the single-source-of-truth parser and conservation assertions from the repository root:

```bash
python3 benchmark/scripts/parse_logs.py
```

Optional CLI flags:
- `--markdown-only`: print only the Markdown Master Evidence Table.
- `--latex-only`: print only the LaTeX `booktabs` Master Evidence Table.

## Compiling Sketches

- **BAVA v2.2.0 (`sketches/bava_v2.2.0/`)**: Sketches include `"bava.h"` from the BAVA C99 library ([`include/bava.h`](../include/bava.h), [`src/*.c`](../src/)). Copy `include/bava.h` and `src/*.c` into the sketch directory before building with Arduino IDE or `arduino-cli` (the repository places headers in `include/` for CMake/ESP-IDF/PlatformIO compatibility rather than Arduino `src/`). The sender sketch includes [`build_opt.h`](sketches/bava_v2.2.0/BAVA_ESP32_Metrics_Sender/build_opt.h) (`-DBAVA_TX_TIMEOUT=25`).
- **Plain COBS + CRC-16 (`sketches/cobs_crc16/`)**: Completely self-contained zero-external-library framing implementation.
- **SerialTransfer v4.0.0 (`sketches/serialtransfer_v4.0.0/`)**: Requires unmodified PowerBroker2 `SerialTransfer` `v4.0.0` installed in Arduino libraries.

## Latest Verified Results Summary (`BAVA v2.2.0` `RUN_ID=0x6C227CD7`)

Generated directly from raw captures via `python3 benchmark/scripts/parse_logs.py --markdown-only`:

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

