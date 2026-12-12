# BAVA v2.1.0 Reproducible Hardware Benchmark Artifact Bundle

This directory contains the frozen hardware test logs, source sketches, environment specification, deviation log, and single-source-of-truth verification parser for the BAVA v2.1.0 vs. Plain COBS + CRC-16-CCITT vs. SerialTransfer v4.0.0 hardware ablation study (`100,000` syntactic frames + `4,000` semantic `RQ2` frames at `921,600` baud).

## Directory Layout

- [`RUN_INDEX.md`](RUN_INDEX.md) — Canonical log-to-`RUN_ID`, SHA-256 checksum, and version traceability table.
- [`ENVIRONMENT.md`](ENVIRONMENT.md) — Hardware bench wiring, clocks, timeouts, PRNG seed, and toolchains.
- [`DEVIATION_LOG.md`](DEVIATION_LOG.md) — Transparent accounting of raw log anomalies, harness caveats, and metric rounding.
- [`logs/`](logs/) — Byte-for-byte untouched raw serial capture `.txt` logs, `SHA256SUMS.txt`, and `archive/` superseded notes.
- [`sketches/`](sketches/) — Exact ESP32 sender and ESP8266 receiver `.ino` sketches organized by protocol (`bava_v2.1.0/`, `cobs_crc16/`, `serialtransfer_v4.0.0/`).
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

- **BAVA v2.1.0 (`sketches/bava_v2.1.0/`)**: Sketches include `"bava.h"` from the BAVA C99 library (`include/bava.h`, `src/*.c`). Install or symlink this repository in your Arduino `libraries/` folder (or pass `--library .` to `arduino-cli compile`).
- **Plain COBS + CRC-16 (`sketches/cobs_crc16/`)**: Completely self-contained zero-external-library framing implementation.
- **SerialTransfer v4.0.0 (`sketches/serialtransfer_v4.0.0/`)**: Requires unmodified PowerBroker2 `SerialTransfer` `v4.0.0` installed in Arduino libraries.

