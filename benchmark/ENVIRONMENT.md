# Benchmark Hardware & Toolchain Environment

## Hardware Test Bench

- **Master / Fault Injector (TX):** ESP32 DevKit V1 @ `240 MHz`
  - **Monitor UART (`UART_MONITOR`):** USB `Serial` @ `115,200` baud (single unified integer CSV & report log; zero secondary prints on slave).
  - **Datalink UART (`UART_DATALINK`):** Hardware `Serial1` on `GPIO 16` (RX) / `GPIO 17` (TX) @ `921,600` baud (`8N1`), `setRxBufferSize(1024)`.
  - **RTT Hardware Probe:** `GPIO 4` (`PIN_LATENCY_GPIO`), toggled HIGH immediately prior to TX encode and LOW upon matching 1-byte ACK or `TX_TIMEOUT_MS`.
- **Slave / Receiver Under Test (RX):** ESP8266 (`NodeMCU v2`) @ `80 MHz`
  - **RF Isolation:** WiFi completely disabled (`WiFi.persistent(false); WiFi.mode(WIFI_OFF); WiFi.forceSleepBegin(); delay(1);`).
  - **Datalink UART (`USE_UART0_SWAP=1`):** Hardware `Serial` swapped via `Serial.swap()` to `D7` (`GPIO 13` RX) / `D8` (`GPIO 15` TX) @ `921,600` baud (`8N1`), `setRxBufferSize(1024)`.
  - **Status & Probe Pins:** `LED_BUILTIN` (`GPIO 2` / `D4`, active-LOW), `GPIO 5` (`D1`, `PIN_RX_LATENCY_GPIO`) for one-way decode isolation.

## Experimental Constants & Fault Schedule

- **Warm-Up Gate:** `20` consecutive `0x00` sequence-tagged ACKs (`seq_num = 0`, `telemetry[0] = RUN_ID`) prior to frame `1`.
- **Syntactic Campaign (`RQ1`):** `BENCHMARK_TOTAL_FRAMES = 100000UL`, reported in `100` windows of `WINDOW_SIZE = 1000`.
- **Wire Fault Injection:** `FAULT_EVERY_N_FRAMES = 75UL` (`1,333` injected frames total), deterministic `xorshift32` with `PRNG_SEED = 0xBAFA2026UL`, rotating across `10` wire fault modes (`((seq / 75) % 10) + 1`) strictly after CRC & framing encoding.
- **Decoupled Timeouts:** `TX_TIMEOUT_MS = 25UL`, `RX_TIMEOUT_MS = 100UL`, `WAIT_GUARD_MS = 45UL` (eliminates timer-race ambiguity on Mode 5 trailing-delimiter corruption).
- **Equal-Reply Parity (Rule R24):** Receiver sends a 1-byte sequence-tagged application ACK (`seq & 0xFF`) for Plain COBS + CRC-16 (`7 B` wire) and SerialTransfer v4.0.0 (`5 B` wire) to match BAVA's native 1-byte `BAVA_WRITE_ACK` (`8 B` wire).
- **Semantic Fault Campaign (`RQ2`):** `4,000` valid-CRC frames (`RQ2_CASES_PER_MODE = 1000UL` per sub-test):
  1. Unregistered variable/packet IDs (`0x10..0xFF` skipping protocol IDs, sizes `1..32 B`)
  2. Registered `0x05` ID with wrong payload lengths (`0..31 B`)
  3. Writes targeting 4 read-only guard slots (`0x07, 0x09, 0x0A, 0x0B` at `1, 4, 8, 16 B`)
  4. Oversize payload writes (`33..64 B` on ID `0x05`)

## Compared Protocol Baselines

1. **BAVA v2.2.0 (`sketches/bava_v2.2.0/`):** Static-memory C99 validation layer (`sizeof(bava_handle_t) = 688 B`), `COBS + 0x00`, `CRC-16-CCITT`, fixed 32-byte payload cap, registered ID/length table, and fail-closed `READ_ONLY` commit gate (`47 B` round-trip wire: `39 B` TX + `8 B` ACK). Uses `build_opt.h` (`-DBAVA_TX_TIMEOUT=25`) on ESP32 sender.
2. **Plain COBS + CRC-16-CCITT (`sketches/cobs_crc16/`):** Standalone static-memory framing-only baseline (`sizeof(cobs_crc16_handle_t) = 240 B`), `COBS + 0x00`, `CRC-16-CCITT`, `64 B` framing ceiling, zero ID/size/permission registry (`45 B` round-trip wire: `38 B` TX + `7 B` ACK).
3. **SerialTransfer v4.0.0 (`sketches/serialtransfer_v4.0.0/`):** Unmodified PowerBroker2 `SerialTransfer` library (`v4.0.0`, `sizeof(SerialTransfer) = 560 B`), length-prefixed framing (`0x7E | ID | LEN | PAYLOAD | CRC-8`), `FaultInjectingStream` wrapper (`41 B` round-trip wire: `36 B` TX + `5 B` ACK).

## Software Toolchain Versions

| Component | Version / Source | Status |
| :--- | :--- | :--- |
| `arduino-cli` | `1.2.2` (commit `1.2.2-1`) | Verified locally via `arduino-cli version` |
| `esp32:esp32` board core | `3.3.12` | Verified locally via `arduino-cli core list` |
| `esp8266:esp8266` board core | `3.1.2` | Verified locally via `arduino-cli core list` |
| `SerialTransfer` Arduino library | `4.0.0` (PowerBroker2) | Verified locally (`/home/bava/Arduino/libraries/SerialTransfer/library.properties`) |
| Arduino IDE GUI (if used) | `[CONFIRM_LOCALLY]` | Fill in exact IDE version if flashed from GUI instead of `arduino-cli` |
| Host OS / Python | Linux / Python 3 stdlib | Verified locally for `parse_logs.py` |

