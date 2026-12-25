# Benchmark Deviation & Caveat Log

This document records observed anomalies, raw-capture artifacts, cross-library structural asymmetries, and integer-truncation discrepancies transparently so reviewers can audit every reported figure against the untouched raw logs.

| Deviation ID | Scope | Observation | Status / Handling |
| :--- | :--- | :--- | :--- |
| **DEV-01** | `cobs_test_outputlog.txt` capture prefix | File contains an earlier stray line (`3000,985,...`) and an aborted `2,000`-frame boot (`RUN_ID=0x7D0D40F3`) preceding the canonical `100,000`-frame + `RQ2` run (`RUN_ID=0x17EB5387`, starting at line 30). | Raw file kept byte-for-byte untouched; [`scripts/parse_logs.py`](scripts/parse_logs.py) selects `RUN_ID=0x17EB5387` exclusively and discards everything outside that run's boundary. |
| **DEV-02** | SerialTransfer v4.0.0 bursts & CRC-8 escape | Observed `298` unexplained burst losses (`Unexplained_Clean: 298`), `1` silent corruption (`Silent_Corrupt: 1`, CRC-8 escape on Mode 8), `1` lost ACK (`Lost_ACKs: 1`), and `1` stale ACK (`Stale_ACKs_Ignored: 1`) under this harness (`RUN_ID=0x8095E7C9`). | Reported strictly as *"observed under this harness"*; root-cause isolation of the multi-window burst drops is deferred to v2. |
| **DEV-03** | Cross-library fault-mode asymmetry | SerialTransfer v4.0.0 uses length-prefixed framing (`[0x7E][ID][LEN][PAYLOAD][CRC-8]`) with no trailing stop byte—so Mode 5 (`out_size - 1`) mutates `CRC-8` (degenerate with Mode 4)—and skips non-`0x7E` pre-frame noise via start-byte hunting, recovering `133/133` Mode 9 frames cleanly (whereas COBS reads pre-frame noise into the first overhead block and rejects `133/133`). | Documented explicitly via mode-mapping table below and `# NOTE_MODE5` in the capture log; per-mode rejection totals across libraries are not compared 1:1. |
| **DEV-04** | Integer truncation on firmware `ppm` printouts | Firmware `snprintf()` calls avoid floats (zero-observer rule) and truncate integer division (`1347` for `133 / 98667`, `2250` for `3,000,000 / 1333`, `3028` for `298 / 98384`). | [`scripts/parse_logs.py`](scripts/parse_logs.py) preserves raw integer log printouts and recomputes exact floating-point and half-up/nearest rounded `ppm` (`1,348`, `2,251`, `3,029`) directly from raw frame counts. |

## DEV-03 Cross-Library Mode Asymmetry Reference

| Fault Mode | BAVA v2.2.0 (`COBS + 0x00 + CRC-16`) | Plain COBS + CRC-16 (`COBS + 0x00 + CRC-16`) | SerialTransfer v4.0.0 (`0x7E + LEN + CRC-8`) |
| :--- | :--- | :--- | :--- |
| **Mode 1** (`byte[0] ^= 0xFF`) | Corrupts first COBS overhead byte (`133/133` rejected, `0` collateral) | Corrupts first COBS overhead byte (`133/133` rejected, `0` collateral) | Corrupts `0x7E` start byte (`133/133` rejected, `7` collateral) |
| **Mode 3** (premature truncation) | Ends early at `0x00` (`134/134` rejected, `0` collateral) | Ends early at `0x00` (`134/134` rejected, `0` collateral) | Length count overruns into frame `k+1` (`134/134` rejected, `134` collateral) |
| **Mode 5** (trailing byte `-> 0xFF`) | Corrupts `0x00` delimiter; merges `k+1` (`133/133` rejected, `133` collateral) | Corrupts `0x00` delimiter; merges `k+1` (`133/133` rejected, `133` collateral) | **Degenerate with Mode 4**: no stop byte; mutates `CRC-8` (`133/133` rejected, `0` collateral) |
| **Mode 7** (random byte drop) | Delimiter `0x00` intact; fails COBS/LEN/CRC (`133/133` rejected, `0` collateral) | Delimiter `0x00` intact; fails COBS/LEN/CRC (`133/133` rejected, `0` collateral) | Expected payload length misses `1 B` from `k+1` (`133/133` rejected, `129` collateral) |
| **Mode 8** (random byte insert) | Rejected at Gate 2/3/4 (`133/133` rejected, `0` collateral) | Rejected (`133/133` rejected, `0` collateral) | `3` unexpected ACKs (`1` `Silent_Corrupt` CRC-8 escape), `2` collateral |
| **Mode 9** (1–3 B pre-frame noise) | Corrupts initial COBS overhead count (`133/133` rejected) | Corrupts initial COBS overhead count (`133/133` rejected) | Start-byte scanner skips pre-frame noise (`133/133` recovered, `0` corruption) |

