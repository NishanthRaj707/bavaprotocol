#!/usr/bin/env python3
"""Single-source-of-truth verifier and table generator for BAVA v2.2.0 benchmark logs.

Reads the three canonical serial capture logs from benchmark/logs/ strictly by RUN_ID,
validates all 100 CSV windows and frame-conservation invariants, computes exact RTT
percentiles and rounded ppm rates, and prints publication-ready Markdown and LaTeX tables.
"""

from __future__ import annotations

import argparse
import dataclasses
import math
import re
import statistics
import sys
from pathlib import Path
from typing import Dict, List, Optional


CSV_HEADER = (
    "Sent,Win_OK,Win_Lost,Actual_Inj,Min_us,p50_us,Avg_us,p95_us,p99_us,"
    "Max_us,Act_Bps,Net_Bps,Pure_Enc_Cyc,Heap_Delta,Stack_Free_B,Unexplained_Seq"
)


@dataclasses.dataclass(frozen=True)
class ProtocolSpec:
    """Metadata describing one canonical benchmark log."""

    key: str
    display_name: str
    latex_name: str
    log_filename: str
    run_id: str
    wire_bytes: int
    expect_zero_unexplained: bool


CANONICAL_SPECS: List[ProtocolSpec] = [
    ProtocolSpec(
        key="bava",
        display_name="BAVA v2.2.0",
        latex_name=r"\textbf{BAVA v2.2.0}",
        log_filename="bava_test_outputlog.txt",
        run_id="0x6C227CD7",
        wire_bytes=47,  # 39 B TX + 8 B native BAVA_WRITE_ACK
        expect_zero_unexplained=True,
    ),
    ProtocolSpec(
        key="cobs_crc16",
        display_name="Plain COBS + CRC-16",
        latex_name="Plain COBS + CRC-16",
        log_filename="cobs_test_outputlog.txt",
        run_id="0x17EB5387",
        wire_bytes=45,  # 38 B TX + 7 B equal-reply PKT_ID_ACK
        expect_zero_unexplained=True,
    ),
    ProtocolSpec(
        key="serialtransfer",
        display_name="SerialTransfer v4.0.0",
        latex_name="SerialTransfer v4.0.0",
        log_filename="serialtransfer_test_outputlog.txt",
        run_id="0x8095E7C9",
        wire_bytes=41,  # 36 B TX + 5 B equal-reply PKT_ID_ACK
        expect_zero_unexplained=False,
    ),
]


@dataclasses.dataclass
class WindowRow:
    """Single 1,000-frame benchmark window parsed from CSV."""

    sent: int
    win_ok: int
    win_lost: int
    actual_inj: int
    min_us: int
    p50_us: int
    avg_us: int
    p95_us: int
    p99_us: int
    max_us: int
    act_bps: int
    net_bps: int
    pure_enc_cyc: int
    heap_delta: int
    stack_free_b: int
    unexplained_seq: str


@dataclasses.dataclass
class ParsedRun:
    """Complete parsed metrics and derived stats for one canonical RUN_ID."""

    spec: ProtocolSpec
    static_ram_bytes: int
    baseline_free_heap: int
    windows: List[WindowRow]
    # TX summary
    total_sent: int
    ok_acks: int
    fault_injected: int
    total_clean_sent: int
    firmware_clean_loss_ppm: int
    unmasked_clean: int
    collateral_losses: int
    unexplained_clean: int
    stale_acks_ignored: int
    # RX sequence summary
    committed: int
    missing_seq: int
    seq_gaps: int
    out_of_order: int
    dup: int
    lost_acks: int
    uart_ore: int
    max_seq: int
    # RX diag & integrity
    diag_reject_events: int
    crc_rejects: int
    frame_rejects: int
    len_rejects: int
    sem_rejects: int
    silent_corrupt: int
    # RX CPU
    rx_decode_min_cyc: int
    rx_decode_avg_cyc: int
    rx_decode_max_cyc: int
    rx_max_byte_cyc: int
    # Mode breakdown: mode -> {sent, rejected, unexpected_ack, collateral}
    per_mode: Dict[int, Dict[str, int]]
    # RQ2 semantic campaign
    rq2_total: int
    rq2_ok_ack: int
    rq2_not_found: int
    rq2_size: int
    rq2_ro: int
    rq2_timeout: int
    rq2_oversize_drop: int
    rq2_oversize_reply: int
    rq2_rx_sem_reject: int
    rq2_rx_len_reject: int
    rq2_unauthorized_accepts: int
    rq2_ro_intact: bool

    # Exact derived metrics
    @property
    def rtt_p50_median(self) -> int:
        return int(round_half_up(statistics.median(w.p50_us for w in self.windows)))

    @property
    def rtt_p99_median(self) -> int:
        return int(round_half_up(statistics.median(w.p99_us for w in self.windows)))

    @property
    def avg_enc_cyc(self) -> int:
        return int(round_half_up(statistics.mean(w.pure_enc_cyc for w in self.windows)))

    @property
    def avg_act_bps(self) -> int:
        return int(round_half_up(statistics.mean(w.act_bps for w in self.windows)))

    @property
    def avg_net_bps(self) -> int:
        return int(round_half_up(statistics.mean(w.net_bps for w in self.windows)))

    @property
    def exact_clean_loss_ppm(self) -> float:
        return (self.collateral_losses + self.unexplained_clean) * 1_000_000.0 / self.total_clean_sent

    @property
    def rounded_clean_loss_ppm(self) -> int:
        return round_half_up(self.exact_clean_loss_ppm)

    @property
    def exact_silent_corrupt_bound_ppm(self) -> float:
        if self.silent_corrupt == 0:
            return 3_000_000.0 / self.fault_injected
        return self.silent_corrupt * 1_000_000.0 / self.fault_injected

    @property
    def rounded_silent_corrupt_bound_ppm(self) -> int:
        return round_half_up(self.exact_silent_corrupt_bound_ppm)

    @property
    def exact_unmasked_clean_bound_ppm(self) -> float:
        if self.unexplained_clean == 0:
            return 3_000_000.0 / self.unmasked_clean
        return self.unexplained_clean * 1_000_000.0 / self.unmasked_clean

    @property
    def rounded_unmasked_clean_bound_ppm(self) -> int:
        return round_half_up(self.exact_unmasked_clean_bound_ppm)


def round_half_up(value: float) -> int:
    """Deterministic round-half-up to nearest integer for publication tables."""
    return int(math.floor(value + 0.5))


def extract_run_lines(raw_text: str, target_run_id: str) -> List[str]:
    """Extracts lines belonging exclusively to the specified canonical RUN_ID."""
    lines = raw_text.splitlines()
    marker = f"[WARMUP] Synchronizing link for RUN_ID={target_run_id}"
    start_idx: Optional[int] = None
    for idx, line in enumerate(lines):
        if marker in line:
            start_idx = idx
            break
    if start_idx is None:
        raise ValueError(f"Canonical marker '{marker}' not found in log")

    run_lines: List[str] = []
    for line in lines[start_idx:]:
        run_lines.append(line)
        if line.startswith("[FINISHED]"):
            break
        if len(run_lines) > 1 and "[WARMUP] Synchronizing link for RUN_ID=" in line:
            # Unexpected new run before [FINISHED]
            run_lines.pop()
            break
    if not run_lines or not run_lines[-1].startswith("[FINISHED]"):
        raise ValueError(f"Run {target_run_id} did not terminate with [FINISHED]")
    return run_lines


def _search_int(pattern: str, text: str, label: str) -> int:
    match = re.search(pattern, text)
    if not match:
        raise ValueError(f"Failed to parse {label} using pattern: {pattern}")
    return int(match.group(1))


def parse_canonical_run(log_path: Path, spec: ProtocolSpec) -> ParsedRun:
    """Parses one canonical log file strictly isolated by spec.run_id."""
    raw_text = log_path.read_text(encoding="utf-8", errors="strict")
    run_lines = extract_run_lines(raw_text, spec.run_id)
    block = "\n".join(run_lines)

    static_ram = _search_int(r"# STATIC_RAM_BYTES:[^=]+=\s*(\d+)", block, "STATIC_RAM_BYTES")
    baseline_heap = _search_int(r"# BASELINE_FREE_HEAP_BYTES:\s*(\d+)", block, "BASELINE_FREE_HEAP_BYTES")

    if CSV_HEADER not in run_lines:
        raise ValueError(f"{spec.log_filename}: CSV header missing inside {spec.run_id}")
    hdr_idx = run_lines.index(CSV_HEADER)

    windows: List[WindowRow] = []
    for line in run_lines[hdr_idx + 1 :]:
        if line.startswith("="):
            break
        parts = line.split(",")
        if len(parts) != 16:
            raise ValueError(f"{spec.log_filename}: Malformed CSV row: {line}")
        windows.append(
            WindowRow(
                sent=int(parts[0]),
                win_ok=int(parts[1]),
                win_lost=int(parts[2]),
                actual_inj=int(parts[3]),
                min_us=int(parts[4]),
                p50_us=int(parts[5]),
                avg_us=int(parts[6]),
                p95_us=int(parts[7]),
                p99_us=int(parts[8]),
                max_us=int(parts[9]),
                act_bps=int(parts[10]),
                net_bps=int(parts[11]),
                pure_enc_cyc=int(parts[12]),
                heap_delta=int(parts[13]),
                stack_free_b=int(parts[14]),
                unexplained_seq=parts[15].strip(),
            )
        )

    # Parse # ESP32_TX line (handles both BAVA/COBS Mode5_Collateral and SerialTransfer Inj_Collateral)
    total_sent = _search_int(r"# ESP32_TX -> .*?Total_Sent:(\d+)", block, "Total_Sent")
    ok_acks = _search_int(r"# ESP32_TX -> .*?OK_ACKs:(\d+)", block, "OK_ACKs")
    fault_injected = _search_int(r"# ESP32_TX -> .*?Fault_Injected:(\d+)", block, "Fault_Injected")
    total_clean_sent = _search_int(r"# ESP32_TX -> .*?Total_Clean_Sent:(\d+)", block, "Total_Clean_Sent")
    fw_clean_loss_ppm = _search_int(
        r"# ESP32_TX -> .*?Total_Clean_Loss_ppm:(\d+)", block, "Total_Clean_Loss_ppm"
    )
    unmasked_clean = _search_int(r"# ESP32_TX -> .*?Unmasked_Clean:(\d+)", block, "Unmasked_Clean")
    m_coll = re.search(r"# ESP32_TX -> .*?(?:Mode5_Collateral|Inj_Collateral):(\d+)", block)
    if not m_coll:
        raise ValueError(f"{spec.log_filename}: Collateral field not found in # ESP32_TX")
    collateral_losses = int(m_coll.group(1))
    unexplained_clean = _search_int(
        r"# ESP32_TX -> .*?Unexplained_Clean:(\d+)", block, "Unexplained_Clean"
    )
    m_stale = re.search(r"# ESP32_TX -> .*?Stale_ACKs_Ignored:(\d+)", block)
    stale_acks_ignored = int(m_stale.group(1)) if m_stale else 0

    # Parse # ESP8266_RX_SEQ
    committed = _search_int(r"# ESP8266_RX_SEQ -> .*?Committed:(\d+)", block, "Committed")
    missing_seq = _search_int(r"# ESP8266_RX_SEQ -> .*?Missing_Seq:(\d+)", block, "Missing_Seq")
    seq_gaps = _search_int(r"# ESP8266_RX_SEQ -> .*?Gaps:(\d+)", block, "Gaps")
    out_of_order = _search_int(r"# ESP8266_RX_SEQ -> .*?OutOfOrder:(\d+)", block, "OutOfOrder")
    dup = _search_int(r"# ESP8266_RX_SEQ -> .*?Dup:(\d+)", block, "Dup")
    lost_acks = _search_int(r"# ESP8266_RX_SEQ -> .*?Lost_ACKs:(\d+)", block, "Lost_ACKs")
    uart_ore = _search_int(r"# ESP8266_RX_SEQ -> .*?UART_ORE:(\d+)", block, "UART_ORE")
    max_seq = _search_int(r"# ESP8266_RX_SEQ -> .*?Max_Seq:(\d+)", block, "Max_Seq")

    # Parse # ESP8266_RX_DIAG
    diag_m = re.search(
        r"# ESP8266_RX_DIAG -> Diag_Reject_Events:(\d+) \((?:CRC16|CRC8):(\d+), "
        r"(?:Frame/COBS|Frame/Stale):(\d+), Len:(\d+), Sem:(\d+)\)",
        block,
    )
    if not diag_m:
        raise ValueError(f"{spec.log_filename}: Failed to parse # ESP8266_RX_DIAG")
    diag_reject_events = int(diag_m.group(1))
    crc_rejects = int(diag_m.group(2))
    frame_rejects = int(diag_m.group(3))
    len_rejects = int(diag_m.group(4))
    sem_rejects = int(diag_m.group(5))

    silent_corrupt = _search_int(r"# ESP8266_RX_INTEGRITY -> Silent_Corrupt:(\d+)", block, "Silent_Corrupt")

    cpu_m = re.search(
        r"# ESP8266_RX_CPU -> Decode Cycles at 80MHz \(Min/Avg/Max\): (\d+) / (\d+) / (\d+) \| Max Byte Cyc: (\d+)",
        block,
    )
    if not cpu_m:
        raise ValueError(f"{spec.log_filename}: Failed to parse # ESP8266_RX_CPU")

    # Parse # PER_MODE_SUMMARY
    per_mode: Dict[int, Dict[str, int]] = {}
    for m_match in re.finditer(
        r"#\s+Mode\s+(\d+)\s*->\s*Sent:(\d+)\s*\|\s*Rejected:(\d+)\s*\|\s*Unexpected_ACK:(\d+)\s*\|\s*Collateral:(\d+)",
        block,
    ):
        mode_id = int(m_match.group(1))
        per_mode[mode_id] = {
            "sent": int(m_match.group(2)),
            "rejected": int(m_match.group(3)),
            "unexpected_ack": int(m_match.group(4)),
            "collateral": int(m_match.group(5)),
        }

    # Parse # RQ2_SEMANTIC_GATE_REPORT and # RQ2_ESP8266_RX
    rq2_total = _search_int(r"# RQ2_SEMANTIC_GATE_REPORT -> .*?Total:(\d+)", block, "RQ2 Total")
    rq2_ok_ack = _search_int(r"# RQ2_SEMANTIC_GATE_REPORT -> .*?OK_ACK:(\d+)", block, "RQ2 OK_ACK")
    rq2_not_found = _search_int(r"# RQ2_SEMANTIC_GATE_REPORT -> .*?NOT_FOUND:(\d+)", block, "RQ2 NOT_FOUND")
    rq2_size = _search_int(r"# RQ2_SEMANTIC_GATE_REPORT -> .*?SIZE:(\d+)", block, "RQ2 SIZE")
    rq2_ro = _search_int(r"# RQ2_SEMANTIC_GATE_REPORT -> .*?RO:(\d+)", block, "RQ2 RO")
    rq2_timeout = _search_int(r"# RQ2_SEMANTIC_GATE_REPORT -> .*?TIMEOUT:(\d+)", block, "RQ2 TIMEOUT")
    rq2_oversize_drop = _search_int(
        r"# RQ2_SEMANTIC_GATE_REPORT -> .*?OVERSIZE_DROP:(\d+)", block, "RQ2 OVERSIZE_DROP"
    )
    rq2_oversize_reply = _search_int(
        r"# RQ2_SEMANTIC_GATE_REPORT -> .*?OVERSIZE_REPLY:(\d+)", block, "RQ2 OVERSIZE_REPLY"
    )

    rq2_rx_sem = _search_int(r"# RQ2_ESP8266_RX -> .*?Sem_Reject:(\d+)", block, "RQ2 Sem_Reject")
    rq2_rx_len = _search_int(r"# RQ2_ESP8266_RX -> .*?Len_Reject:(\d+)", block, "RQ2 Len_Reject")
    rq2_unauth_m = re.search(
        r"# RQ2_ESP8266_RX -> .*?(?:Unauthorized_Commits|Lib_Accepted_Unfiltered):(\d+)", block
    )
    if not rq2_unauth_m:
        raise ValueError(f"{spec.log_filename}: Failed to parse RQ2 accepted/unauthorized count")
    rq2_unauth = int(rq2_unauth_m.group(1))
    rq2_ro_m = re.search(r"# RQ2_ESP8266_RX -> .*?All_4_RO_Intact:(YES|NO)", block)
    if not rq2_ro_m:
        raise ValueError(f"{spec.log_filename}: Failed to parse All_4_RO_Intact")
    rq2_ro_intact = rq2_ro_m.group(1) == "YES"

    return ParsedRun(
        spec=spec,
        static_ram_bytes=static_ram,
        baseline_free_heap=baseline_heap,
        windows=windows,
        total_sent=total_sent,
        ok_acks=ok_acks,
        fault_injected=fault_injected,
        total_clean_sent=total_clean_sent,
        firmware_clean_loss_ppm=fw_clean_loss_ppm,
        unmasked_clean=unmasked_clean,
        collateral_losses=collateral_losses,
        unexplained_clean=unexplained_clean,
        stale_acks_ignored=stale_acks_ignored,
        committed=committed,
        missing_seq=missing_seq,
        seq_gaps=seq_gaps,
        out_of_order=out_of_order,
        dup=dup,
        lost_acks=lost_acks,
        uart_ore=uart_ore,
        max_seq=max_seq,
        diag_reject_events=diag_reject_events,
        crc_rejects=crc_rejects,
        frame_rejects=frame_rejects,
        len_rejects=len_rejects,
        sem_rejects=sem_rejects,
        silent_corrupt=silent_corrupt,
        rx_decode_min_cyc=int(cpu_m.group(1)),
        rx_decode_avg_cyc=int(cpu_m.group(2)),
        rx_decode_max_cyc=int(cpu_m.group(3)),
        rx_max_byte_cyc=int(cpu_m.group(4)),
        per_mode=per_mode,
        rq2_total=rq2_total,
        rq2_ok_ack=rq2_ok_ack,
        rq2_not_found=rq2_not_found,
        rq2_size=rq2_size,
        rq2_ro=rq2_ro,
        rq2_timeout=rq2_timeout,
        rq2_oversize_drop=rq2_oversize_drop,
        rq2_oversize_reply=rq2_oversize_reply,
        rq2_rx_sem_reject=rq2_rx_sem,
        rq2_rx_len_reject=rq2_rx_len,
        rq2_unauthorized_accepts=rq2_unauth,
        rq2_ro_intact=rq2_ro_intact,
    )


def verify_conservation(run: ParsedRun) -> None:
    """Asserts every window and frame-conservation invariant on a parsed run."""
    name = run.spec.display_name
    assert len(run.windows) == 100, f"{name}: expected 100 windows, got {len(run.windows)}"
    expected_sent = [(i + 1) * 1000 for i in range(100)]
    actual_sent = [w.sent for w in run.windows]
    assert actual_sent == expected_sent, f"{name}: Sent column mismatch"

    sum_win_ok = sum(w.win_ok for w in run.windows)
    sum_win_lost = sum(w.win_lost for w in run.windows)
    sum_inj = sum(w.actual_inj for w in run.windows)

    assert run.total_sent == 100_000, f"{name}: Total_Sent != 100000 ({run.total_sent})"
    assert sum_win_ok == run.ok_acks, f"{name}: sum(Win_OK) {sum_win_ok} != OK_ACKs {run.ok_acks}"
    assert sum_win_ok + sum_win_lost == 100_000, f"{name}: sum(Win_OK)+sum(Win_Lost) != 100000"
    assert sum_inj == run.fault_injected == 1333, f"{name}: fault_injected mismatch ({sum_inj} vs {run.fault_injected})"
    assert run.committed + run.missing_seq == 100_000, f"{name}: Committed+Missing_Seq != 100000"
    assert run.committed - run.ok_acks == run.lost_acks, f"{name}: Committed-OK_ACKs != Lost_ACKs"
    assert run.total_clean_sent + run.fault_injected == 100_000, f"{name}: clean+fault != 100000"
    assert (
        run.total_clean_sent - run.collateral_losses == run.unmasked_clean
    ), f"{name}: clean-collateral != unmasked_clean"
    assert all(w.heap_delta == 0 for w in run.windows), f"{name}: non-zero Heap_Delta observed"
    assert run.uart_ore == 0, f"{name}: UART_ORE != 0 ({run.uart_ore})"
    assert run.max_seq == 100_000, f"{name}: Max_Seq != 100000 ({run.max_seq})"

    if run.spec.expect_zero_unexplained:
        assert run.unexplained_clean == 0, f"{name}: Unexplained_Clean != 0 ({run.unexplained_clean})"
        assert all(w.unexplained_seq == "NONE" for w in run.windows), f"{name}: Unexplained_Seq != NONE"

    assert len(run.per_mode) == 10, f"{name}: expected 10 modes, got {len(run.per_mode)}"
    assert sum(m["sent"] for m in run.per_mode.values()) == run.fault_injected, f"{name}: mode_sent sum mismatch"
    assert sum(m["collateral"] for m in run.per_mode.values()) == run.collateral_losses, (
        f"{name}: mode_collateral sum mismatch"
    )
    assert run.rq2_total == 4000, f"{name}: RQ2 Total != 4000 ({run.rq2_total})"
    assert run.rq2_ro_intact, f"{name}: RO guard buffers mutated"


def format_markdown_table(runs: List[ParsedRun]) -> str:
    """Generates a Markdown Master Evidence Table."""
    headers = [
        "Metric",
        runs[0].spec.display_name,
        runs[1].spec.display_name,
        runs[2].spec.display_name,
    ]
    rows = [
        ["Canonical `RUN_ID`", *(f"`{r.spec.run_id}`" for r in runs)],
        ["Round-Trip Wire Size (`32 B` write + `1 B` ACK)", *(f"{r.spec.wire_bytes} B" for r in runs)],
        ["Static State RAM (`sizeof(handle)`)", *(f"{r.static_ram_bytes} B" for r in runs)],
        ["Syntactic Frames Sent (`Total_Sent`)", *(f"{r.total_sent:,}" for r in runs)],
        ["Clean Delivery (`OK_ACKs` / `Committed`)", *(f"{r.ok_acks:,} / {r.committed:,}" for r in runs)],
        ["Wire Faults Injected (`Fault_Injected`)", *(f"{r.fault_injected:,}" for r in runs)],
        ["Injection Collateral Losses", *(f"{r.collateral_losses:,}" for r in runs)],
        ["Unexplained Clean Losses (`Unexplained_Clean`)", *(f"{r.unexplained_clean:,}" for r in runs)],
        [
            "Total Clean Loss (`ppm`, exact -> rounded)",
            *(f"{r.exact_clean_loss_ppm:,.1f} -> {r.rounded_clean_loss_ppm:,}" for r in runs),
        ],
        [
            "Unmasked Clean 95% Bound / Rate (`ppm`)",
            *(
                f"<= {r.rounded_unmasked_clean_bound_ppm:,} (3/N)"
                if r.unexplained_clean == 0
                else f"{r.rounded_unmasked_clean_bound_ppm:,} (obs)"
                for r in runs
            ),
        ],
        [
            "Silent Corruptions (`Silent_Corrupt`)",
            *(f"{r.silent_corrupt:,}" for r in runs),
        ],
        [
            "Silent Corrupt 95% Bound / Rate (`ppm`)",
            *(
                f"<= {r.rounded_silent_corrupt_bound_ppm:,} (3/N)"
                if r.silent_corrupt == 0
                else f"{r.rounded_silent_corrupt_bound_ppm:,} (obs)"
                for r in runs
            ),
        ],
        ["RTT Median `p50` across 100 windows (`us`)", *(f"{r.rtt_p50_median:,}" for r in runs)],
        ["RTT `p99` median across 100 windows (`us`)", *(f"{r.rtt_p99_median:,}" for r in runs)],
        ["Active Goodput (`Act_Bps`, mean)", *(f"{r.avg_act_bps:,} B/s" for r in runs)],
        ["Net Goodput (`Net_Bps`, mean)", *(f"{r.avg_net_bps:,} B/s" for r in runs)],
        ["ESP32 Pure Encode Cycles (`Pure_Enc_Cyc`, mean)", *(f"{r.avg_enc_cyc:,} cyc" for r in runs)],
        ["ESP8266 RX Decode Cycles (`Min/Avg/Max`)", *(f"{r.rx_decode_min_cyc:,}/{r.rx_decode_avg_cyc:,}/{r.rx_decode_max_cyc:,}" for r in runs)],
        ["Heap Delta Across 100 Windows (`Heap_Delta`)", *("0 B" for _ in runs)],
        ["RQ2 Unauthorized / Unfiltered Accepts (`4,000` tests)", *(f"{r.rq2_unauthorized_accepts:,} / {r.rq2_total:,}" for r in runs)],
        ["RQ2 Semantic Rejects (`Sem + Len`)", *(f"{r.rq2_rx_sem_reject + r.rq2_rx_len_reject:,}" for r in runs)],
    ]

    col_widths = [max(len(str(row[i])) for row in [headers, *rows]) for i in range(4)]

    def fmt_row(cols: List[str]) -> str:
        return "| " + " | ".join(cols[i].ljust(col_widths[i]) for i in range(4)) + " |"

    sep = "| " + " | ".join((":" + "-" * (col_widths[i] - 1)) if i == 0 else ("-" * (col_widths[i] - 1) + ":") for i in range(4)) + " |"
    return "\n".join([fmt_row(headers), sep, *(fmt_row(r) for r in rows)])


def format_latex_table(runs: List[ParsedRun]) -> str:
    """Generates a publication-ready LaTeX booktabs Master Evidence Table."""
    lines = [
        r"\begin{table*}[t]",
        r"\centering",
        r"\caption{Unified Hardware Ablation Results (100,000 Syntactic + 4,000 Semantic Frames at 921,600~baud)}",
        r"\label{tab:master_evidence}",
        r"\begin{tabular}{@{}lccc@{}}",
        r"\toprule",
        f"Metric & {runs[0].spec.latex_name} & {runs[1].spec.latex_name} & {runs[2].spec.latex_name} \\\\",
        r"\midrule",
        f"Canonical \\texttt{{RUN\\_ID}} & \\texttt{{{runs[0].spec.run_id}}} & \\texttt{{{runs[1].spec.run_id}}} & \\texttt{{{runs[2].spec.run_id}}} \\\\",
        "Wire Overhead (32\\,B TX + 1\\,B ACK) & " + " & ".join(f"{r.spec.wire_bytes}\\,B" for r in runs) + r" \\",
        "Static Handle Footprint & " + " & ".join(f"{r.static_ram_bytes}\\,B" for r in runs) + r" \\",
        "Committed Frames (\\texttt{RX\\_OK}) & " + " & ".join(f"{r.committed:,}" for r in runs) + r" \\",
        "Injection Collateral Losses & " + " & ".join(f"{r.collateral_losses:,}" for r in runs) + r" \\",
        "Unexplained Clean Losses & " + " & ".join(f"{r.unexplained_clean:,}" for r in runs) + r" \\",
        "Total Clean Loss (ppm, rounded) & " + " & ".join(f"{r.rounded_clean_loss_ppm:,}" for r in runs) + r" \\",
        "Silent Corruptions (\\texttt{CRC-32} check) & " + " & ".join(f"{r.silent_corrupt:,}" for r in runs) + r" \\",
        "Silent Corrupt 95\\% Bound / Rate (ppm) & "
        + " & ".join(
            f"$\\le$ {r.rounded_silent_corrupt_bound_ppm:,}"
            if r.silent_corrupt == 0
            else f"{r.rounded_silent_corrupt_bound_ppm:,} (obs.)"
            for r in runs
        )
        + r" \\",
        "RTT Median $p_{50}$ / $p_{99}$ ($\\mu$s) & "
        + " & ".join(f"{r.rtt_p50_median:,} / {r.rtt_p99_median:,}" for r in runs)
        + r" \\",
        "Active / Net Goodput (B/s) & "
        + " & ".join(f"{r.avg_act_bps:,} / {r.avg_net_bps:,}" for r in runs)
        + r" \\",
        "TX Encode / RX Decode Cycles & "
        + " & ".join(f"{r.avg_enc_cyc:,} / {r.rx_decode_avg_cyc:,}" for r in runs)
        + r" \\",
        "Runtime Heap Growth (\\texttt{Heap\\_Delta}) & 0\\,B & 0\\,B & 0\\,B \\\\",
        r"\midrule",
        "RQ2 Rejects (\\texttt{Sem+Len} / 4,000) & "
        + " & ".join(f"{r.rq2_rx_sem_reject + r.rq2_rx_len_reject:,}" for r in runs)
        + r" \\",
        "RQ2 Unauthorized Accepts (/ 4,000) & "
        + " & ".join(f"{r.rq2_unauthorized_accepts:,}" for r in runs)
        + r" \\",
        r"\bottomrule",
        r"\end{tabular}",
        r"\end{table*}",
    ]
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify canonical BAVA benchmark logs and emit tables.")
    parser.add_argument("--markdown-only", action="store_true", help="Emit only Markdown table.")
    parser.add_argument("--latex-only", action="store_true", help="Emit only LaTeX booktabs table.")
    args = parser.parse_args()

    logs_dir = Path(__file__).resolve().parent.parent / "logs"
    runs: List[ParsedRun] = []

    for spec in CANONICAL_SPECS:
        log_path = logs_dir / spec.log_filename
        if not log_path.is_file():
            print(f"[ERROR] Missing canonical log: {log_path}", file=sys.stderr)
            return 1
        parsed = parse_canonical_run(log_path, spec)
        verify_conservation(parsed)
        runs.append(parsed)

    if not args.latex_only and not args.markdown_only:
        print("[OK] Verified 100/100 windows and all conservation invariants across 3 canonical runs:")
        for r in runs:
            print(
                f"  - {r.spec.display_name} ({r.spec.run_id}): "
                f"OK_ACKs={r.ok_acks}, Committed={r.committed}, "
                f"CleanLoss={r.exact_clean_loss_ppm:.2f} ppm (rounded {r.rounded_clean_loss_ppm} vs fw {r.firmware_clean_loss_ppm}), "
                f"SilentCorruptBound={r.exact_silent_corrupt_bound_ppm:.2f} ppm (rounded {r.rounded_silent_corrupt_bound_ppm})"
            )
        print()

    if not args.latex_only:
        print("### Master Evidence Table (Markdown)\n")
        print(format_markdown_table(runs))
        print()

    if not args.markdown_only:
        print("### Master Evidence Table (LaTeX booktabs)\n")
        print(format_latex_table(runs))

    return 0


if __name__ == "__main__":
    raise SystemExit(main())

