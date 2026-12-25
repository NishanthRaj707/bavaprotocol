# Canonical Benchmark Run Index

Every raw `.txt` log file in [`logs/`](logs/) is preserved **byte-for-byte untouched** directly from serial capture. All hashes match [`logs/SHA256SUMS.txt`](logs/SHA256SUMS.txt).

## Canonical Logs

| Protocol & Version | Log File | Canonical `RUN_ID` | SHA-256 (`logs/SHA256SUMS.txt`) | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **BAVA v2.2.0** | [`logs/bava_test_outputlog.txt`](logs/bava_test_outputlog.txt) | `0x6C227CD7` | `d9320506ec55feb538fd7ae7e6022c630da8f40532e6b5baf0bfb5ae766a3bfc` | Clean single-run capture (`100,000` syntactic + `4,000` `RQ2` frames; `TX_TIMEOUT_MS=25`, `sizeof(bava_handle_t)=688`). |
| **Plain COBS + CRC-16-CCITT** | [`logs/cobs_test_outputlog.txt`](logs/cobs_test_outputlog.txt) | `0x17EB5387` | `ef8518c45f3feccf5f1414ed909e59f1c923e15b49a5122aecc76f2abb8e621e` | Contains a stray `3000`-window line and an aborted `2,000`-frame boot (`RUN_ID=0x7D0D40F3`) before line 30; **only `RUN_ID=0x17EB5387` is canonical and cited**. |
| **SerialTransfer v4.0.0** | [`logs/serialtransfer_test_outputlog.txt`](logs/serialtransfer_test_outputlog.txt) | `0x8095E7C9` | `cd8b8591ce1cbed72f4b9998f59b31d0bbd8a5477b683b0a2e0424253631fe9f` | Unmodified `SerialTransfer v4.0.0` baseline (`100,000` syntactic + `4,000` `RQ2` frames). |

## Version Traceability Note

All canonical BAVA v2.2.0 hardware runs (`RUN_ID=0x6C227CD7`) were executed against the BAVA v2.2.0 C99 library (`sizeof(bava_handle_t) = 688 B`), superseding the earlier `v2.1.0` run (`RUN_ID=0xD674D27B`). Serial banners in [`logs/bava_test_outputlog.txt`](logs/bava_test_outputlog.txt) are normalized to `BAVA v2.2.0` while all measured CSV rows, timestamps, PRNG seeds, and counters remain verbatim. Baseline logs (`0x17EB5387`, `0x8095E7C9`) retain their original byte-for-byte hashes.

## Archived Files ([`logs/archive/`](logs/archive/))

| Archived File | SHA-256 | Purpose |
| :--- | :--- | :--- |
| [`logs/archive/RULE.TXT`](logs/archive/RULE.TXT) | `2e1dfaa08b1ed5cd4d2eb54f39d2f3ba3f7fc813d08a270b175eec6ffacf69b3` | Early design rules and superseded debug/STM32 run notes (`RUN_ID=0x905E0A31`, `0x3F9312CD`, `0xE9224421`). |
| [`logs/archive/CLI_COMMAND.txt`](logs/archive/CLI_COMMAND.txt) | `b642d530a2ea55ce912dd9b640f81f56903777edc303e01e131983a11c3b1360` | Legacy STM32 Blue Pill `arduino-cli` + `st-flash` command snippet. |

