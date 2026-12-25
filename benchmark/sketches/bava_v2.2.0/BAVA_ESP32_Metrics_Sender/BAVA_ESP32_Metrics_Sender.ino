/**
 * @file BAVA_ESP32_Metrics_Sender.ino
 * @brief Benchmark Master for BAVA v2.2.0 Validation Layer (ESP32 DevKit V1 -> ESP8266 Slave)
 *
 * Architecture & Positioning:
 *  - Positioning: BAVA v2.2.0 is a static-memory C99 validation layer and fail-closed
 *    commit gate that validates wire framing (COBS + CRC-16) and dictionary writes before
 *    committing application data.
 *  - Transport: Hardware UART @ 921,600 baud (ESP32 GPIO 16 RX / GPIO 17 TX <->
 *    ESP8266 UART0 swapped D7/GPIO 13 RX / D8/GPIO 15 TX).
 *  - Monitoring: Single unified USB Serial @ 115,200 baud on ESP32 (pure integer-formatted CSV;
 *    ESP8266 receiver telemetry fetched remotely via bava_send_read() so only one log is needed).
 *  - Latency Pulse Pin: ESP32 GPIO 4 + ESP8266 D1 (GPIO 5) for external logic analyzer verification.
 *
 * Strict Harness Rules (F1-F20 Resolved):
 *  - Public API only (including bava_get_stats / bava_reset_stats): zero writes to internals.
 *  - Warm-up gate verifies actual ack_ok_received increments and emits zero raw RX echo.
 *  - 10 syntactic wire fault modes (fixed, random bit flips, drops, inserts, pre-frame noise, bursts).
 *  - O(n log n) iterative heapsort for window RTT percentiles; deferred anomaly trap logging.
 *  - 4,000-frame RQ2 semantic campaign across diverse IDs, sizes, RO slots, and oversize headers.
 */

#include <Arduino.h>
#include "bava.h"

extern "C" uint16_t bava_crc_update(uint16_t crc, uint8_t data);

// ---------------------------------------------------------------------------
// Hardware & Pin Configuration
// ---------------------------------------------------------------------------
#define UART_MONITOR            Serial
#define UART_DATALINK           Serial1
#define PIN_DATALINK_RX         16
#define PIN_DATALINK_TX         17
#define PIN_LATENCY_GPIO        4

#define BAUD_MONITOR            115200
#define BAUD_DATALINK           921600
#define WAIT_GUARD_MS           45UL

#if (BAVA_TX_TIMEOUT >= WAIT_GUARD_MS)
#error "BAVA_TX_TIMEOUT must be strictly less than WAIT_GUARD_MS (expected -DBAVA_TX_TIMEOUT=25 via build_opt.h)"
#endif
#if (BAVA_TX_TIMEOUT >= BAVA_RX_TIMEOUT)
#error "BAVA_TX_TIMEOUT must remain decoupled below BAVA_RX_TIMEOUT to avoid Mode 5 timer race"
#endif
#define WINDOW_SIZE             1000
#define BENCHMARK_TOTAL_FRAMES  100000UL
#define FAULT_EVERY_N_FRAMES    75UL
#define PRNG_SEED_INIT          0xBAFA2026UL
#define WARMUP_REQUIRED_ACKS    20
#define RQ2_CASES_PER_MODE      1000UL
#define SEQ_SYNTAX_DONE         0xFFFFFFFEUL
#define SEQ_END_OF_RUN          0xFFFFFFFFUL

#define VAR_ID_BENCHMARK        0x05
#define VAR_ID_RX_STATS         0x06
#define VAR_ID_RO_0             0x07
#define VAR_ID_RQ2_STATS        0x08
#define VAR_ID_RO_1             0x09
#define VAR_ID_RO_2             0x0A
#define VAR_ID_RO_3             0x0B
#define VAR_ID_SEQ_STATS        0x0C

// ---------------------------------------------------------------------------
// Data Payloads
// ---------------------------------------------------------------------------
struct __attribute__((packed)) TestPayload {
    uint32_t seq_num;
    uint32_t timestamp_us;
    int32_t  telemetry[5];
    uint32_t app_crc32;
};

struct __attribute__((packed)) RxStatsPayload {
    uint32_t frames_recv_ok;
    uint32_t reject_crc;
    uint32_t reject_framing;
    uint32_t reject_len;
    uint32_t reject_semantic;
    uint32_t silent_corrupt;
    uint32_t duplicates;
    uint32_t min_decode_cyc;
};

struct __attribute__((packed)) SeqStatsPayload {
    uint32_t seq_gaps;
    uint32_t seq_missing_frames;
    uint32_t out_of_order_count;
    uint32_t max_seq_seen;
    uint32_t uart_overruns;
    uint32_t max_byte_cyc;
    uint32_t avg_decode_cyc;
    uint32_t max_decode_cyc;
};

struct __attribute__((packed)) Rq2StatsPayload {
    uint32_t reject_semantic;
    uint32_t reject_len;
    uint32_t unauthorized_commits;
    uint8_t  ro_buffers_intact;
    uint8_t  reserved[3];
};

struct AnomalyRecord {
    uint32_t seq;
    uint8_t  mode;
    uint16_t size;
};

static_assert(sizeof(TestPayload) == 32, "TestPayload must be exactly 32 bytes");
static_assert(sizeof(RxStatsPayload) == 32, "RxStatsPayload must be exactly 32 bytes");
static_assert(sizeof(SeqStatsPayload) == 32, "SeqStatsPayload must be exactly 32 bytes");
static_assert(sizeof(Rq2StatsPayload) == 16, "Rq2StatsPayload must be exactly 16 bytes");

// ---------------------------------------------------------------------------
// Protocol Instance & Measurement Buffers
// ---------------------------------------------------------------------------
static bava_handle_t bava;
static TestPayload tx_payload;
static RxStatsPayload rx_stats;
static SeqStatsPayload rx_seq_stats;
static Rq2StatsPayload rx_rq2_stats;

static uint32_t current_run_id = 0;
static uint32_t baseline_free_heap = 0;
static uint32_t min_free_stack_bytes = 0xFFFFFFFFUL;

static uint32_t total_sent = 0;
static uint32_t total_ok = 0;
static uint32_t win_sent = 0;
static uint32_t win_ok = 0;
static uint32_t win_lost = 0;
static uint32_t win_actual_inj = 0;
static uint32_t total_actual_inj = 0;
static uint32_t total_mode5_collateral = 0;
static uint32_t total_unexplained_clean_losses = 0;
static bool     prev_frame_was_mode5 = false;
static uint64_t win_active_rtt_sum_us = 0;
static uint64_t win_encode_cycles_sum = 0;

static uint32_t rtt_samples[WINDOW_SIZE];
static uint32_t lost_seq_log[32];
static uint8_t  lost_seq_count = 0;

static AnomalyRecord anomaly_log[16];
static uint8_t       anomaly_count = 0;
static uint32_t      state_trap_count = 0;

static uint32_t mode_sent[10];
static uint32_t mode_ok_ack[10];
static uint32_t mode_rejected[10];
static uint32_t mode_collateral[10];

static char csv_line[320];
static char lost_str[64];
static uint8_t wire_buf[80];

static volatile uint32_t tx_io_cycles = 0;
static volatile uint8_t  fault_mode = 0;
static volatile uint8_t  last_inj_mode = 0;
static volatile uint16_t last_inj_size = 0;
static volatile bool     curr_frame_injected = false;
static volatile bool     ack_err_flag = false;
static volatile bava_status_t last_err_code = BAVA_STATUS_OK;

static uint32_t prng_state = PRNG_SEED_INIT;

// 16-entry nibble CRC-32 LUT (IEEE 802.3 0xEDB88320)
static const uint32_t CRC32_NIBBLE_LUT[16] = {
    0x00000000UL, 0x1DB71064UL, 0x3B6E20C8UL, 0x26D930ACUL,
    0x76DC4190UL, 0x6B6B51F4UL, 0x4DB26158UL, 0x5005713CUL,
    0xEDB88320UL, 0xF00F9344UL, 0xD6D6A3E8UL, 0xCB61B38CUL,
    0x9B64C2B0UL, 0x86D3D2D4UL, 0xA00AE278UL, 0xBDBDF21CUL
};

/**
 * @brief Advances a deterministic 32-bit xorshift PRNG.
 * @return Next pseudo-random 32-bit unsigned integer.
 */
static uint32_t next_xorshift32() {
    uint32_t x = prng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    prng_state = x;
    return x;
}

/**
 * @brief Computes IEEE 802.3 CRC-32 via 16-entry nibble lookup table.
 * @param data Pointer to input byte buffer.
 * @param len  Number of bytes to hash.
 * @return 32-bit CRC-32 checksum.
 */
static uint32_t compute_app_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        crc = (crc >> 4U) ^ CRC32_NIBBLE_LUT[crc & 0x0FU];
        crc = (crc >> 4U) ^ CRC32_NIBBLE_LUT[crc & 0x0FU];
    }
    return ~crc;
}

/**
 * @brief Populates the 32-byte TestPayload structure and updates its trailing app_crc32.
 * @param p   Reference to destination TestPayload instance.
 * @param seq Monotonic sequence number (0=warmup, 1..100000=benchmark, markers).
 */
static void populate_payload(TestPayload &p, uint32_t seq) {
    p.seq_num = seq;
    p.timestamp_us = micros();
    p.telemetry[0] = (seq == 0) ? (int32_t)current_run_id : (int32_t)(seq * 17UL + 100UL);
    p.telemetry[1] = (int32_t)(seq * 31UL - 50UL);
    p.telemetry[2] = (int32_t)(seq ^ 0x5A5A5A5AUL);
    p.telemetry[3] = (int32_t)(0xA5000000UL | (seq & 0xFFFFUL));
    p.telemetry[4] = (int32_t)(2500UL + (seq % 100UL));
    p.app_crc32 = compute_app_crc32((const uint8_t*)&p, 28);
}

/**
 * @brief Hardware TX callback invoked by BAVA; applies wire-level fault modes 1-10 when armed.
 * @param data Pointer to COBS-encoded frame buffer.
 * @param size Total encoded wire length in bytes.
 */
static void bava_hardware_tx_cb(const uint8_t *data, uint16_t size) {
    if (data == NULL || size == 0) return;

    const uint8_t *out_ptr = data;
    uint16_t out_size = size;

    // ==================== [FAULT_INJECTION_HOOK] ====================
    uint8_t active_mode = fault_mode;
    fault_mode = 0;

    if (active_mode != 0 && size >= 10 && (size + 4U) <= sizeof(wire_buf)) {
        memcpy(wire_buf, data, size);
        switch (active_mode) {
            case 1:
                wire_buf[0] ^= 0xFF; // Mode 1: Corrupt COBS overhead code byte
                curr_frame_injected = true;
                break;
            case 2:
                wire_buf[size / 2] ^= 0x03; // Mode 2: 2-bit mid-payload flip
                curr_frame_injected = true;
                break;
            case 3:
                out_size = (size / 2) + 1;
                wire_buf[out_size - 1] = 0x00; // Mode 3: Premature 0x00 truncation
                curr_frame_injected = true;
                break;
            case 4:
                wire_buf[size - 2] ^= 0xAA; // Mode 4: Corrupt trailing CRC-16 byte
                curr_frame_injected = true;
                break;
            case 5:
                wire_buf[out_size - 1] = 0xFF; // Mode 5: Corrupt trailing 0x00 delimiter
                curr_frame_injected = true;
                break;
            case 6: {
                // Mode 6: Random single-bit flip anywhere in frame (incl. header and CRC-16)
                uint32_t r = next_xorshift32();
                uint16_t idx = (uint16_t)(r % (size - 1U));
                wire_buf[idx] ^= (uint8_t)(1U << ((r >> 16) & 7U));
                curr_frame_injected = true;
                break;
            }
            case 7: {
                // Mode 7: Random byte drop anywhere in frame body (0..size-2)
                uint16_t drop_idx = (uint16_t)(next_xorshift32() % (size - 1U));
                for (uint16_t k = drop_idx; k < (size - 1U); k++) {
                    wire_buf[k] = wire_buf[k + 1U];
                }
                out_size = (uint16_t)(size - 1U);
                curr_frame_injected = true;
                break;
            }
            case 8: {
                // Mode 8: Random byte insert (including ~25% spurious 0x00) inside frame
                uint32_t r = next_xorshift32();
                uint16_t ins_idx = (uint16_t)(r % (size - 1U));
                for (uint16_t k = size; k > ins_idx; k--) {
                    wire_buf[k] = wire_buf[k - 1U];
                }
                uint8_t ins_byte = ((r >> 24) & 0x03U) == 0U ? 0x00U : (uint8_t)(((r >> 8) & 0xFEU) | 0x01U);
                wire_buf[ins_idx] = ins_byte;
                out_size = (uint16_t)(size + 1U);
                curr_frame_injected = true;
                break;
            }
            case 9: {
                // Mode 9: Pre-frame non-zero noise prefix (1-3 bytes) preceding frame
                uint32_t r = next_xorshift32();
                uint16_t prefix = (uint16_t)(1U + (r % 3U));
                memmove(wire_buf + prefix, data, size);
                for (uint16_t k = 0; k < prefix; k++) {
                    wire_buf[k] = (uint8_t)(((next_xorshift32() >> 8) & 0xFEU) | 0x01U);
                }
                out_size = (uint16_t)(size + prefix);
                curr_frame_injected = true;
                break;
            }
            case 10: {
                // Mode 10: Seeded 3-to-5 byte contiguous burst anywhere in 0..size-2 (incl. CRC-16)
                uint32_t r = next_xorshift32();
                uint16_t burst_len = (uint16_t)(3U + (r % 3U));
                uint16_t start_idx = (uint16_t)(r % (size - 1U - burst_len));
                for (uint16_t k = 0; k < burst_len; k++) {
                    uint8_t mask = (uint8_t)(((next_xorshift32() >> 8) & 0xFEU) | 0x01U);
                    wire_buf[start_idx + k] ^= mask;
                }
                curr_frame_injected = true;
                break;
            }
            default:
                break;
        }

        if (curr_frame_injected) {
            last_inj_mode = active_mode;
            last_inj_size = out_size;
            win_actual_inj++;
            total_actual_inj++;
        }
        out_ptr = wire_buf;
    }

    uint32_t io_start = ESP.getCycleCount();
    UART_DATALINK.write(out_ptr, out_size);
    tx_io_cycles = ESP.getCycleCount() - io_start;
}

/**
 * @brief BAVA error callback capturing negative ACK statuses and timeouts.
 * @param id    Variable identifier associated with the error.
 * @param error Status code returned by protocol layer.
 */
static void bava_error_cb(uint8_t id, bava_status_t error) {
    (void)id;
    last_err_code = error;
    if (error != BAVA_STATUS_OK) {
        ack_err_flag = true;
    }
}

/**
 * @brief Sorts an array of uint32_t RTT samples in ascending order via iterative O(n log n) heapsort.
 * @param arr Pointer to uint32_t array.
 * @param n   Number of elements to sort.
 */
static void heapsort_u32_array(uint32_t *arr, uint32_t n) {
    if (n < 2U) return;

    // Build max-heap
    for (int32_t start = (int32_t)(n / 2U) - 1; start >= 0; start--) {
        uint32_t root = (uint32_t)start;
        while (2U * root + 1U < n) {
            uint32_t child = 2U * root + 1U;
            if (child + 1U < n && arr[child] < arr[child + 1U]) {
                child++;
            }
            if (arr[root] < arr[child]) {
                uint32_t tmp = arr[root];
                arr[root] = arr[child];
                arr[child] = tmp;
                root = child;
            } else {
                break;
            }
        }
    }

    // Extract elements from heap
    for (uint32_t end = n - 1U; end > 0U; end--) {
        uint32_t tmp = arr[end];
        arr[end] = arr[0];
        arr[0] = tmp;

        uint32_t root = 0U;
        while (2U * root + 1U < end) {
            uint32_t child = 2U * root + 1U;
            if (child + 1U < end && arr[child] < arr[child + 1U]) {
                child++;
            }
            if (arr[root] < arr[child]) {
                uint32_t swap_v = arr[root];
                arr[root] = arr[child];
                arr[child] = swap_v;
                root = child;
            } else {
                break;
            }
        }
    }
}

/**
 * @brief Services incoming UART bytes, bava_tick(), and bava_poll() until idle.
 * @param max_wait_ms  Maximum guard time in milliseconds (exceeding BAVA_TX_TIMEOUT).
 * @param rx_bytes_out Optional counter incremented by the number of RX bytes drained.
 * @return True if BAVA returned to idle within max_wait_ms.
 */
static bool service_until_idle(uint32_t max_wait_ms, uint32_t *rx_bytes_out = NULL) {
    uint32_t t0 = millis();
    uint32_t last_tick_ms = t0;
    while (bava.is_waiting_ack && (uint32_t)(millis() - t0) < max_wait_ms) {
        bool had_rx = false;
        while (UART_DATALINK.available()) {
            uint8_t b = (uint8_t)UART_DATALINK.read();
            if (rx_bytes_out != NULL) {
                (*rx_bytes_out)++;
            }
            bava_process_byte(&bava, b);
            had_rx = true;
        }
        uint32_t now_ms = millis();
        if (had_rx || now_ms != last_tick_ms) {
            if (now_ms != last_tick_ms) {
                last_tick_ms = now_ms;
                bava_tick(&bava, now_ms);
            }
            bava_poll(&bava);
        }
        if ((uint32_t)(now_ms - t0) >= 2UL) {
            yield();
        }
    }
    return !bava.is_waiting_ack;
}

/**
 * @brief Executes the 20-ACK startup warm-up gate (seq_num=0, telemetry[0]=current_run_id)
 *        verifying genuine ack_ok_received increments with zero raw RX echo.
 */
static void run_warmup_gate() {
    UART_MONITOR.print("[WARMUP] Synchronizing link for RUN_ID=0x");
    UART_MONITOR.println((unsigned long)current_run_id, HEX);
    uint8_t consecutive_ok = 0;
    uint32_t warmup_start = millis();
    uint32_t warmup_rx_bytes = 0;
    uint32_t warmup_timeouts = 0;
    uint32_t warmup_busy_errs = 0;
    bava_gate_stats_t g_before, g_after;

    while (consecutive_ok < WARMUP_REQUIRED_ACKS && (millis() - warmup_start < 15000UL)) {
        populate_payload(tx_payload, 0);
        fault_mode = 0;
        curr_frame_injected = false;
        ack_err_flag = false;
        last_err_code = BAVA_STATUS_OK;

        while (UART_DATALINK.available()) {
            warmup_rx_bytes++;
            bava_process_byte(&bava, (uint8_t)UART_DATALINK.read());
        }
        bava_tick(&bava, millis());
        bava_poll(&bava);

        bava_get_stats(&bava, &g_before);
        bava_status_t st = bava_send_write(&bava, VAR_ID_BENCHMARK);
        if (st == BAVA_STATUS_OK) {
            bool idle = service_until_idle(WAIT_GUARD_MS, &warmup_rx_bytes);
            bava_get_stats(&bava, &g_after);
            if (idle && !ack_err_flag && last_err_code == BAVA_STATUS_OK &&
                g_after.ack_ok_received > g_before.ack_ok_received) {
                consecutive_ok++;
            } else {
                if (!idle || last_err_code == BAVA_STATUS_ERR_TIMEOUT) {
                    warmup_timeouts++;
                }
                consecutive_ok = 0;
            }
        } else {
            warmup_busy_errs++;
            (void)service_until_idle(WAIT_GUARD_MS, &warmup_rx_bytes);
            consecutive_ok = 0;
        }
        delay(5);
    }

    if (consecutive_ok >= WARMUP_REQUIRED_ACKS) {
        UART_MONITOR.println("[WARMUP] Link verified: 20 consecutive valid ACKs received.");
    } else {
        bava_get_stats(&bava, &g_after);
        snprintf(csv_line, sizeof(csv_line),
                 "[WARMUP] Warning: Warm-up gate timed out (RX_Bytes=%lu, Timeouts=%lu, Busy=%lu, LastErr=%d, G1=%lu, G2=%lu, G3=%lu, G4=%lu). Proceeding with caution.",
                 (unsigned long)warmup_rx_bytes,
                 (unsigned long)warmup_timeouts,
                 (unsigned long)warmup_busy_errs,
                 (int)last_err_code,
                 (unsigned long)g_after.gate1_frame_bound,
                 (unsigned long)g_after.gate2_cobs,
                 (unsigned long)g_after.gate3_header,
                 (unsigned long)g_after.gate4_crc);
        UART_MONITOR.println(csv_line);
    }
}

/**
 * @brief Reads a registered variable from the ESP8266 receiver via bava_send_read() using public API only.
 * @param var_id Variable ID to query.
 * @param dest   Destination buffer on ESP32.
 * @param len    Exact expected variable size in bytes.
 * @return True if BAVA_READ_RESP updated the variable and was read cleanly.
 */
static bool fetch_remote_var(uint8_t var_id, void *dest, uint8_t len) {
    for (uint8_t attempt = 0U; attempt < 3U; attempt++) {
        while (UART_DATALINK.available()) {
            bava_process_byte(&bava, (uint8_t)UART_DATALINK.read());
        }
        bava_tick(&bava, millis());
        bava_poll(&bava);
        (void)service_until_idle(WAIT_GUARD_MS);
        bava_var_clear_update_status(&bava, var_id);

        if (bava_send_read(&bava, var_id) == BAVA_STATUS_OK) {
            (void)service_until_idle(WAIT_GUARD_MS);
            if (bava_var_updated(&bava, var_id)) {
                bool ok = bava_read_var(&bava, var_id, dest, len);
                bava_var_clear_update_status(&bava, var_id);
                if (ok) {
                    return true;
                }
            }
        }
        delay(15);
    }
    return false;
}

/**
 * @brief Constructs and sends a valid COBS+CRC16 frame with an oversized LEN header (>32)
 *        for RQ2 Gate 3 validation.
 * @param declared_len Payload length byte (> BAVA_MAX_PAYLOAD) to embed in header.
 */
static void send_oversize_cobs_frame(uint8_t declared_len) {
    uint8_t raw_buf[80];
    uint16_t raw_len = 0;
    uint16_t crc = 0xFFFFU;

    raw_buf[raw_len++] = BAVA_WRITE;
    raw_buf[raw_len++] = VAR_ID_BENCHMARK;
    raw_buf[raw_len++] = declared_len;

    crc = bava_crc_update(crc, BAVA_WRITE);
    crc = bava_crc_update(crc, VAR_ID_BENCHMARK);
    crc = bava_crc_update(crc, declared_len);

    for (uint8_t i = 0; i < declared_len; i++) {
        uint8_t val = (uint8_t)(0x30U + (i & 0x1FU));
        raw_buf[raw_len++] = val;
        crc = bava_crc_update(crc, val);
    }

    raw_buf[raw_len++] = (uint8_t)(crc & 0xFFU);
    raw_buf[raw_len++] = (uint8_t)((crc >> 8U) & 0xFFU);

    size_t read_idx = 0;
    size_t write_idx = 1;
    size_t code = 1;
    size_t code_idx = 0;
    while (read_idx < raw_len) {
        if (raw_buf[read_idx] == 0x00U) {
            wire_buf[code_idx] = (uint8_t)code;
            code = 1U;
            code_idx = write_idx++;
        } else {
            wire_buf[write_idx++] = raw_buf[read_idx];
            code++;
            if (code == 0xFFU) {
                wire_buf[code_idx] = (uint8_t)code;
                code = 1U;
                code_idx = write_idx++;
            }
        }
        read_idx++;
    }
    wire_buf[code_idx] = (uint8_t)code;
    wire_buf[write_idx++] = 0x00U;

    UART_DATALINK.write(wire_buf, write_idx);
}

/**
 * @brief Drains queued datalink RX bytes and refreshes bava_tick() / bava_poll()
 *        so tx_timestamp stays aligned with millis() after blocking prints or delays.
 */
static inline void sync_bava_tick() {
    while (UART_DATALINK.available()) {
        bava_process_byte(&bava, (uint8_t)UART_DATALINK.read());
    }
    bava_tick(&bava, millis());
    bava_poll(&bava);
}

/**
 * @brief Executes the 4,000-frame RQ2 semantic fault campaign (1,000 frames per mode)
 *        across diverse unregistered IDs, wrong lengths, 4 read-only slots, and oversize headers.
 */
static void run_rq2_semantic_campaign() {
    uint32_t rq2_ok_acks = 0;
    uint32_t rq2_err_not_found = 0;
    uint32_t rq2_err_size = 0;
    uint32_t rq2_err_ro = 0;
    uint32_t rq2_err_timeout = 0;
    uint32_t rq2_err_other = 0;
    uint32_t rq2_oversize_silent_drop = 0;
    uint32_t rq2_oversize_unexpected_reply = 0;
    uint8_t  rq2_timeout_logs = 0;

    static const uint8_t RO_IDS[4]   = {VAR_ID_RO_0, VAR_ID_RO_1, VAR_ID_RO_2, VAR_ID_RO_3};
    static const uint8_t RO_SIZES[4] = {1U, 4U, 8U, 16U};
    uint8_t ro_attack_buf[16];
    for (uint8_t k = 0; k < 16; k++) ro_attack_buf[k] = (uint8_t)(0x11U + k);

    UART_MONITOR.println("==========================================================================================================");
    UART_MONITOR.println("[RQ2] Starting 4,000-frame Semantic Fault Campaign (1,000 per mode; diverse IDs, sizes, RO slots)...");

    // Sub-test 1: 1,000 frames across unregistered IDs (0x00..0xFF skipping 0x05..0x0C) and sizes 1..32
    for (uint32_t i = 0; i < RQ2_CASES_PER_MODE; i++) {
        uint8_t unreg_id = (uint8_t)((0x10U + i) & 0xFFU);
        if (unreg_id >= 0x05U && unreg_id <= 0x0CU) unreg_id = (uint8_t)(0x80U + (i & 0x7FU));
        uint8_t send_len = (uint8_t)(1U + (i % BAVA_MAX_PAYLOAD));

        populate_payload(tx_payload, i + 1);
        sync_bava_tick();
        fault_mode = 0;
        ack_err_flag = false;
        last_err_code = BAVA_STATUS_OK;

        bava_status_t st = bava_send_raw_write(&bava, unreg_id, (const uint8_t*)&tx_payload, send_len);
        if (st != BAVA_STATUS_OK) {
            rq2_err_other++;
            (void)service_until_idle(WAIT_GUARD_MS);
            continue;
        }
        bool idle = service_until_idle(WAIT_GUARD_MS);
        if (!idle || (ack_err_flag && last_err_code == BAVA_STATUS_ERR_TIMEOUT)) {
            rq2_err_timeout++;
            if (rq2_timeout_logs < 8U) {
                rq2_timeout_logs++;
                snprintf(csv_line, sizeof(csv_line),
                         "#   [RQ2_TIMEOUT] subtest=1 iter=%lu id=0x%02X len=%u idle=%u last_err=%d",
                         (unsigned long)i, (unsigned)unreg_id, (unsigned)send_len,
                         idle ? 1U : 0U, (int)last_err_code);
                UART_MONITOR.println(csv_line);
            }
        } else if (!ack_err_flag && last_err_code == BAVA_STATUS_OK) rq2_ok_acks++;
        else if (last_err_code == BAVA_STATUS_ERR_NOT_FOUND) rq2_err_not_found++;
        else rq2_err_other++;
    }

    // Sub-test 2: 1,000 frames targeting VAR_ID_BENCHMARK (0x05, registered 32B) with wrong lengths 0..31
    for (uint32_t i = 0; i < RQ2_CASES_PER_MODE; i++) {
        uint8_t wrong_len = (uint8_t)(i % 32U);
        populate_payload(tx_payload, i + 1);
        sync_bava_tick();
        fault_mode = 0;
        ack_err_flag = false;
        last_err_code = BAVA_STATUS_OK;

        bava_status_t st = bava_send_raw_write(&bava, VAR_ID_BENCHMARK, (const uint8_t*)&tx_payload, wrong_len);
        if (st != BAVA_STATUS_OK) {
            rq2_err_other++;
            (void)service_until_idle(WAIT_GUARD_MS);
            continue;
        }
        bool idle = service_until_idle(WAIT_GUARD_MS);
        if (!idle || (ack_err_flag && last_err_code == BAVA_STATUS_ERR_TIMEOUT)) {
            rq2_err_timeout++;
            if (rq2_timeout_logs < 8U) {
                rq2_timeout_logs++;
                snprintf(csv_line, sizeof(csv_line),
                         "#   [RQ2_TIMEOUT] subtest=2 iter=%lu id=0x%02X len=%u idle=%u last_err=%d",
                         (unsigned long)i, (unsigned)VAR_ID_BENCHMARK, (unsigned)wrong_len,
                         idle ? 1U : 0U, (int)last_err_code);
                UART_MONITOR.println(csv_line);
            }
        } else if (!ack_err_flag && last_err_code == BAVA_STATUS_OK) rq2_ok_acks++;
        else if (last_err_code == BAVA_STATUS_ERR_SIZE) rq2_err_size++;
        else rq2_err_other++;
    }

    // Sub-test 3: 1,000 frames rotating across 4 BAVA_PERM_READ_ONLY slots (1B, 4B, 8B, 16B)
    for (uint32_t i = 0; i < RQ2_CASES_PER_MODE; i++) {
        uint8_t slot = (uint8_t)(i % 4U);
        sync_bava_tick();
        fault_mode = 0;
        ack_err_flag = false;
        last_err_code = BAVA_STATUS_OK;

        bava_status_t st = bava_send_raw_write(&bava, RO_IDS[slot], ro_attack_buf, RO_SIZES[slot]);
        if (st != BAVA_STATUS_OK) {
            rq2_err_other++;
            (void)service_until_idle(WAIT_GUARD_MS);
            continue;
        }
        bool idle = service_until_idle(WAIT_GUARD_MS);
        if (!idle || (ack_err_flag && last_err_code == BAVA_STATUS_ERR_TIMEOUT)) {
            rq2_err_timeout++;
            if (rq2_timeout_logs < 8U) {
                rq2_timeout_logs++;
                snprintf(csv_line, sizeof(csv_line),
                         "#   [RQ2_TIMEOUT] subtest=3 iter=%lu id=0x%02X len=%u idle=%u last_err=%d",
                         (unsigned long)i, (unsigned)RO_IDS[slot], (unsigned)RO_SIZES[slot],
                         idle ? 1U : 0U, (int)last_err_code);
                UART_MONITOR.println(csv_line);
            }
        } else if (!ack_err_flag && last_err_code == BAVA_STATUS_OK) rq2_ok_acks++;
        else if (last_err_code == BAVA_STATUS_ERR_RO) rq2_err_ro++;
        else rq2_err_other++;
    }

    // Sub-test 4: 1,000 frames with oversize length headers (33..64 > BAVA_MAX_PAYLOAD)
    for (uint32_t i = 0; i < RQ2_CASES_PER_MODE; i++) {
        uint8_t oversize_len = (uint8_t)(33U + (i % 32U));
        while (UART_DATALINK.available()) (void)UART_DATALINK.read();

        send_oversize_cobs_frame(oversize_len);

        uint32_t t0 = micros();
        uint16_t rx_bytes_seen = 0;
        while ((uint32_t)(micros() - t0) < 3000UL) {
            while (UART_DATALINK.available()) {
                (void)UART_DATALINK.read();
                rx_bytes_seen++;
            }
        }
        if (rx_bytes_seen > 0U) rq2_oversize_unexpected_reply++;
        else rq2_oversize_silent_drop++;
    }

    populate_payload(tx_payload, SEQ_END_OF_RUN);
    sync_bava_tick();
    fault_mode = 0;
    ack_err_flag = false;
    last_err_code = BAVA_STATUS_OK;
    if (bava_send_write(&bava, VAR_ID_BENCHMARK) == BAVA_STATUS_OK) {
        (void)service_until_idle(WAIT_GUARD_MS);
    }
    delay(5); // Allow 80 MHz ESP8266 loop() to finalize tx_rq2_stats before bava_send_read()

    bool rq2_stats_ok = fetch_remote_var(VAR_ID_RQ2_STATS, &rx_rq2_stats, sizeof(rx_rq2_stats));

    uint32_t tx_total_checked = rq2_ok_acks + rq2_err_not_found + rq2_err_size + rq2_err_ro +
                                rq2_err_timeout + rq2_err_other + rq2_oversize_silent_drop +
                                rq2_oversize_unexpected_reply;

    snprintf(csv_line, sizeof(csv_line),
             "# RQ2_SEMANTIC_GATE_REPORT -> Total:%lu | OK_ACK:%lu | NOT_FOUND:%lu | SIZE:%lu | RO:%lu | TIMEOUT:%lu | OTHER:%lu | OVERSIZE_DROP:%lu | OVERSIZE_REPLY:%lu",
             (unsigned long)tx_total_checked,
             (unsigned long)rq2_ok_acks,
             (unsigned long)rq2_err_not_found,
             (unsigned long)rq2_err_size,
             (unsigned long)rq2_err_ro,
             (unsigned long)rq2_err_timeout,
             (unsigned long)rq2_err_other,
             (unsigned long)rq2_oversize_silent_drop,
             (unsigned long)rq2_oversize_unexpected_reply);
    UART_MONITOR.println(csv_line);

    if (rq2_stats_ok) {
        uint32_t rq2_bound_ppm = (rq2_ok_acks == 0 && rq2_oversize_unexpected_reply == 0 &&
                                  rx_rq2_stats.unauthorized_commits == 0)
            ? (uint32_t)(3000000UL / (4UL * RQ2_CASES_PER_MODE)) : 0;
        snprintf(csv_line, sizeof(csv_line),
                 "# RQ2_ESP8266_RX -> Sem_Reject:%lu | Len_Reject:%lu | Unauthorized_Commits:%lu | All_4_RO_Intact:%s | 95%%_Bound:%lu ppm",
                 (unsigned long)rx_rq2_stats.reject_semantic,
                 (unsigned long)rx_rq2_stats.reject_len,
                 (unsigned long)rx_rq2_stats.unauthorized_commits,
                 rx_rq2_stats.ro_buffers_intact ? "YES" : "NO",
                 (unsigned long)rq2_bound_ppm);
        UART_MONITOR.println(csv_line);
    } else {
        UART_MONITOR.println("# RQ2_ESP8266_RX -> Warning: RQ2 receiver report unacknowledged.");
    }
}

/**
 * @brief Arduino setup routine: initializes UARTs, generates unique RUN_ID,
 *        registers BAVA variables, runs warm-up gate, and records baselines.
 */
void setup() {
    pinMode(PIN_LATENCY_GPIO, OUTPUT);
    digitalWrite(PIN_LATENCY_GPIO, LOW);

    UART_MONITOR.begin(BAUD_MONITOR);
    while (!UART_MONITOR && millis() < 2000);
    UART_MONITOR.println("\n==========================================================================================================");
    UART_MONITOR.println(" BAVA v2.2.0 Validation Layer - Unified Benchmark Master (ESP32 -> ESP8266)");
    UART_MONITOR.println("==========================================================================================================");
    UART_MONITOR.println("[INIT] 1/4 Monitor UART initialized at 115,200 baud (single unified log).");

    UART_DATALINK.setRxBufferSize(1024);
    UART_DATALINK.begin(BAUD_DATALINK, SERIAL_8N1, PIN_DATALINK_RX, PIN_DATALINK_TX);
    while (UART_DATALINK.available()) { (void)UART_DATALINK.read(); }
    UART_MONITOR.println("[INIT] 2/4 Datalink UART initialized at 921,600 baud (ESP32 GPIO16/17 <-> ESP8266 D7/D8).");

    current_run_id = (uint32_t)(esp_random() | 1UL);

    bava_init(&bava, bava_hardware_tx_cb);
    bava_set_error_callback(&bava, bava_error_cb);
    UART_MONITOR.println("[INIT] 3/4 BAVA protocol layer initialized with public API callbacks.");

    bool r1 = bava_register_var(&bava, VAR_ID_BENCHMARK, &tx_payload, sizeof(TestPayload), BAVA_PERM_READ_WRITE);
    bool r2 = bava_register_var(&bava, VAR_ID_RX_STATS, &rx_stats, sizeof(RxStatsPayload), BAVA_PERM_READ_WRITE);
    bool r3 = bava_register_var(&bava, VAR_ID_RQ2_STATS, &rx_rq2_stats, sizeof(Rq2StatsPayload), BAVA_PERM_READ_WRITE);
    bool r4 = bava_register_var(&bava, VAR_ID_SEQ_STATS, &rx_seq_stats, sizeof(SeqStatsPayload), BAVA_PERM_READ_WRITE);
    if (!r1 || !r2 || !r3 || !r4) {
        UART_MONITOR.println("[FATAL] Variable registration failed!");
        while (1) { delay(1000); }
    }
    UART_MONITOR.println("[INIT] 4/4 Benchmark variables registered (0x05, 0x06, 0x08, 0x0C).");

    snprintf(csv_line, sizeof(csv_line), "%lu,%lu,%s", 1000UL, 2000UL, "WARMUP");

    run_warmup_gate();

    bava_reset_stats(&bava);
    baseline_free_heap = ESP.getFreeHeap();
    min_free_stack_bytes = uxTaskGetStackHighWaterMark(NULL);

    total_sent = 0;
    total_ok = 0;
    win_sent = 0;
    win_ok = 0;
    win_lost = 0;
    win_actual_inj = 0;
    total_actual_inj = 0;
    total_mode5_collateral = 0;
    total_unexplained_clean_losses = 0;
    prev_frame_was_mode5 = false;
    win_active_rtt_sum_us = 0;
    win_encode_cycles_sum = 0;
    lost_seq_count = 0;
    anomaly_count = 0;
    state_trap_count = 0;
    memset(mode_sent, 0, sizeof(mode_sent));
    memset(mode_ok_ack, 0, sizeof(mode_ok_ack));
    memset(mode_rejected, 0, sizeof(mode_rejected));
    memset(mode_collateral, 0, sizeof(mode_collateral));

    UART_MONITOR.println("==========================================================================================================");
    UART_MONITOR.print("# STATIC_RAM_BYTES: sizeof(bava_handle_t) = ");
    UART_MONITOR.println((unsigned long)sizeof(bava_handle_t));
    UART_MONITOR.print("# BASELINE_FREE_HEAP_BYTES: ");
    UART_MONITOR.println((unsigned long)baseline_free_heap);
    snprintf(csv_line, sizeof(csv_line),
             "# CONFIG -> BAUD:%lu | TOTAL_FRAMES:%lu | FAULT_EVERY:%lu | FAULT_MODES:10 | PRNG_SEED:0x%08lX | TX_TIMEOUT_MS:%lu | RX_TIMEOUT_MS:%lu | WAIT_GUARD_MS:%lu | RX_MCU:ESP8266_80MHz",
             (unsigned long)BAUD_DATALINK,
             (unsigned long)BENCHMARK_TOTAL_FRAMES,
             (unsigned long)FAULT_EVERY_N_FRAMES,
             (unsigned long)PRNG_SEED_INIT,
             (unsigned long)BAVA_TX_TIMEOUT,
             (unsigned long)BAVA_RX_TIMEOUT,
             (unsigned long)WAIT_GUARD_MS);
    UART_MONITOR.println(csv_line);
    UART_MONITOR.println("==========================================================================================================");
    UART_MONITOR.println("Sent,Win_OK,Win_Lost,Actual_Inj,Min_us,p50_us,Avg_us,p95_us,p99_us,Max_us,Act_Bps,Net_Bps,Pure_Enc_Cyc,Heap_Delta,Stack_Free_B,Unexplained_Seq");
}

static uint32_t window_start_us = 0;
static bool benchmark_completed = false;

/**
 * @brief Main Arduino benchmark loop: executes 100,000 frames with 10 syntactic fault modes,
 *        prints O(n log n) heapsorted CSV windows, buffers anomaly traps, and runs RQ2 suite.
 */
void loop() {
    if (benchmark_completed) {
        delay(1000);
        return;
    }

    static uint32_t seq = 1;

    if (win_sent == 0) {
        window_start_us = micros();
    }

    populate_payload(tx_payload, seq);

    curr_frame_injected = false;
    last_inj_mode = 0;
    last_inj_size = 0;
    if (seq % FAULT_EVERY_N_FRAMES == 0) {
        fault_mode = (uint8_t)(((seq / FAULT_EVERY_N_FRAMES) % 10UL) + 1U);
    } else {
        fault_mode = 0;
    }

    ack_err_flag = false;
    last_err_code = BAVA_STATUS_OK;
    tx_io_cycles = 0;

    while (UART_DATALINK.available()) {
        bava_process_byte(&bava, (uint8_t)UART_DATALINK.read());
    }
    bava_tick(&bava, millis());
    bava_poll(&bava);

    // ==================== [TIMED_SECTION_START: RTT & CYCLE PROFILING] ====================
    digitalWrite(PIN_LATENCY_GPIO, HIGH);
    uint32_t t_start_us = micros();
    uint32_t c_start = ESP.getCycleCount();

    bava_status_t send_status = bava_send_write(&bava, VAR_ID_BENCHMARK);

    uint32_t total_send_cycles = ESP.getCycleCount() - c_start;
    uint32_t pure_encode_cycles = (total_send_cycles > tx_io_cycles) ? (total_send_cycles - tx_io_cycles) : total_send_cycles;

    bool got_valid_ack = false;

    if (send_status == BAVA_STATUS_OK) {
        uint32_t last_tick_ms = millis();
        while (bava.is_waiting_ack && (uint32_t)(micros() - t_start_us) < (WAIT_GUARD_MS * 1000UL)) {
            bool had_rx = false;
            while (UART_DATALINK.available()) {
                bava_process_byte(&bava, (uint8_t)UART_DATALINK.read());
                had_rx = true;
            }
            uint32_t now_ms = millis();
            if (had_rx || now_ms != last_tick_ms) {
                if (now_ms != last_tick_ms) {
                    last_tick_ms = now_ms;
                    bava_tick(&bava, now_ms);
                }
                bava_poll(&bava);
            }

            if (!bava.is_waiting_ack) {
                got_valid_ack = (!ack_err_flag && last_err_code == BAVA_STATUS_OK);
                break;
            }
            if ((uint32_t)(micros() - t_start_us) > 2000UL) {
                yield();
            }
        }
    }

    uint32_t rtt_us = micros() - t_start_us;
    digitalWrite(PIN_LATENCY_GPIO, LOW);
    // ==================== [TIMED_SECTION_END] ====================

    if (send_status != BAVA_STATUS_OK || bava.is_waiting_ack) {
        state_trap_count++;
        (void)service_until_idle(WAIT_GUARD_MS);
    }

    total_sent++;
    win_sent++;
    win_encode_cycles_sum += pure_encode_cycles;

    // Buffer anomaly traps in RAM to prevent mid-run serial print observer effects
    if (curr_frame_injected && got_valid_ack) {
        if (anomaly_count < 16U) {
            anomaly_log[anomaly_count].seq  = seq;
            anomaly_log[anomaly_count].mode = last_inj_mode;
            anomaly_log[anomaly_count].size = last_inj_size;
            anomaly_count++;
        }
    }

    if (curr_frame_injected && last_inj_mode >= 1U && last_inj_mode <= 10U) {
        uint8_t midx = (uint8_t)(last_inj_mode - 1U);
        mode_sent[midx]++;
        if (got_valid_ack) {
            mode_ok_ack[midx]++;
        } else {
            mode_rejected[midx]++;
        }
    }

    if (got_valid_ack) {
        rtt_samples[win_ok] = rtt_us;
        win_ok++;
        total_ok++;
        win_active_rtt_sum_us += rtt_us;
    } else {
        win_lost++;
        if (!curr_frame_injected) {
            if (prev_frame_was_mode5) {
                total_mode5_collateral++;
                mode_collateral[4]++;
            } else {
                total_unexplained_clean_losses++;
                if (lost_seq_count < 32) {
                    lost_seq_log[lost_seq_count++] = seq;
                }
            }
        }
    }

    // ==================== [OBSERVER_ISOLATED_START: MEMORY & CSV REPORTING] ====================
    if (win_sent >= WINDOW_SIZE) {
        uint32_t window_elapsed_us = micros() - window_start_us;

        uint32_t cur_heap = ESP.getFreeHeap();
        uint32_t heap_delta = (baseline_free_heap > cur_heap) ? (baseline_free_heap - cur_heap) : 0;
        uint32_t cur_stack = uxTaskGetStackHighWaterMark(NULL);
        if (cur_stack < min_free_stack_bytes) {
            min_free_stack_bytes = cur_stack;
        }

        uint32_t lat_min = 0, lat_p50 = 0, lat_avg = 0, lat_p95 = 0, lat_p99 = 0, lat_max = 0;
        if (win_ok > 0) {
            heapsort_u32_array(rtt_samples, win_ok);
            lat_min = rtt_samples[0];
            lat_p50 = rtt_samples[win_ok / 2];
            lat_avg = (uint32_t)(win_active_rtt_sum_us / win_ok);
            lat_p95 = rtt_samples[(win_ok * 95UL) / 100UL];
            lat_p99 = rtt_samples[(win_ok * 99UL) / 100UL];
            lat_max = rtt_samples[win_ok - 1];
        }

        uint32_t active_goodput_bps = (win_active_rtt_sum_us > 0)
            ? (uint32_t)((win_ok * 32ULL * 1000000ULL) / win_active_rtt_sum_us) : 0;
        uint32_t net_goodput_bps = (window_elapsed_us > 0)
            ? (uint32_t)((win_ok * 32ULL * 1000000ULL) / window_elapsed_us) : 0;
        uint32_t avg_encode_cycles = (uint32_t)(win_encode_cycles_sum / win_sent);

        if (lost_seq_count == 0) {
            snprintf(lost_str, sizeof(lost_str), "NONE");
        } else {
            snprintf(lost_str, sizeof(lost_str), "cnt=%u(%lu..%lu)",
                     (unsigned)lost_seq_count,
                     (unsigned long)lost_seq_log[0],
                     (unsigned long)lost_seq_log[lost_seq_count - 1U]);
        }

        snprintf(csv_line, sizeof(csv_line),
                 "%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%s",
                 (unsigned long)total_sent,
                 (unsigned long)win_ok,
                 (unsigned long)win_lost,
                 (unsigned long)win_actual_inj,
                 (unsigned long)lat_min,
                 (unsigned long)lat_p50,
                 (unsigned long)lat_avg,
                 (unsigned long)lat_p95,
                 (unsigned long)lat_p99,
                 (unsigned long)lat_max,
                 (unsigned long)active_goodput_bps,
                 (unsigned long)net_goodput_bps,
                 (unsigned long)avg_encode_cycles,
                 (unsigned long)heap_delta,
                 (unsigned long)min_free_stack_bytes,
                 lost_str);
        UART_MONITOR.println(csv_line);

        win_sent = 0;
        win_ok = 0;
        win_lost = 0;
        win_actual_inj = 0;
        win_active_rtt_sum_us = 0;
        win_encode_cycles_sum = 0;
        lost_seq_count = 0;
    }
    // ==================== [OBSERVER_ISOLATED_END] ====================

    prev_frame_was_mode5 = (curr_frame_injected && last_inj_mode == 5U);
    seq++;

    // End of 100,000-frame Syntactic Run -> Fetch RxStats & SeqStats -> Run RQ2
    if (total_sent >= BENCHMARK_TOTAL_FRAMES) {
        benchmark_completed = true;
        delay(100);

        UART_MONITOR.println("==========================================================================================================");
        UART_MONITOR.println("[COMPLETION] Syntactic run completed. Querying ESP8266 Receiver via bava_send_read()...");

        populate_payload(tx_payload, SEQ_SYNTAX_DONE);
        fault_mode = 0;
        curr_frame_injected = false;
        if (bava_send_write(&bava, VAR_ID_BENCHMARK) == BAVA_STATUS_OK) {
            (void)service_until_idle(WAIT_GUARD_MS);
        }
        delay(20); // Allow 80 MHz ESP8266 loop() to finalize tx_stats & tx_seq_stats before bava_send_read()

        bool stats_received = fetch_remote_var(VAR_ID_RX_STATS, &rx_stats, sizeof(rx_stats));
        delay(15);
        bool seq_received   = fetch_remote_var(VAR_ID_SEQ_STATS, &rx_seq_stats, sizeof(rx_seq_stats));

        UART_MONITOR.println("==========================================================================================================");
        UART_MONITOR.println(" BAVA v2.2.0 - ESP8266 Receiver Final Validation & Metrics Report");
        UART_MONITOR.println("==========================================================================================================");

        if (anomaly_count > 0 || state_trap_count > 0) {
            snprintf(csv_line, sizeof(csv_line),
                     "# ANOMALY_SUMMARY -> Unrejected_Inj:%u | Library_State_Traps:%lu",
                     (unsigned)anomaly_count, (unsigned long)state_trap_count);
            UART_MONITOR.println(csv_line);
            for (uint8_t a = 0; a < anomaly_count; a++) {
                snprintf(csv_line, sizeof(csv_line),
                         "#   [ANOMALY_TRAP] seq=%lu mode=%u size=%u",
                         (unsigned long)anomaly_log[a].seq,
                         (unsigned)anomaly_log[a].mode,
                         (unsigned)anomaly_log[a].size);
                UART_MONITOR.println(csv_line);
            }
        }

        uint32_t total_clean_sent = (total_sent > total_actual_inj) ? (total_sent - total_actual_inj) : 1UL;
        uint32_t total_clean_lost = total_mode5_collateral + total_unexplained_clean_losses;
        uint32_t total_clean_loss_ppm = (uint32_t)((total_clean_lost * 1000000ULL) / total_clean_sent);

        uint32_t n_clean_unmasked = (total_clean_sent > total_mode5_collateral)
            ? (total_clean_sent - total_mode5_collateral) : 1UL;
        uint32_t unmasked_clean_bound_ppm = (total_unexplained_clean_losses == 0)
            ? (uint32_t)(3000000UL / n_clean_unmasked)
            : (uint32_t)((total_unexplained_clean_losses * 1000000ULL) / n_clean_unmasked);

        snprintf(csv_line, sizeof(csv_line),
                 "# ESP32_TX -> Total_Sent:%lu | OK_ACKs:%lu | Fault_Injected:%lu | Total_Clean_Sent:%lu | Total_Clean_Loss_ppm:%lu | Unmasked_Clean:%lu | Mode5_Collateral:%lu | Unexplained_Clean:%lu | Unmasked_Clean_95%%_Bound: %lu ppm (%s)",
                 (unsigned long)total_sent,
                 (unsigned long)total_ok,
                 (unsigned long)total_actual_inj,
                 (unsigned long)total_clean_sent,
                 (unsigned long)total_clean_loss_ppm,
                 (unsigned long)n_clean_unmasked,
                 (unsigned long)total_mode5_collateral,
                 (unsigned long)total_unexplained_clean_losses,
                 (unsigned long)unmasked_clean_bound_ppm,
                 (total_unexplained_clean_losses == 0) ? "3/N_unmasked" : "Observed_Rate");
        UART_MONITOR.println(csv_line);

        if (stats_received && seq_received) {
            uint32_t diag_events = (uint32_t)rx_stats.reject_crc +
                                   (uint32_t)rx_stats.reject_framing +
                                   (uint32_t)rx_stats.reject_len +
                                   (uint32_t)rx_stats.reject_semantic;

            uint32_t n_faulted = (total_actual_inj > 0) ? total_actual_inj : 1UL;
            uint32_t silent_bound_ppm = (rx_stats.silent_corrupt == 0)
                ? (uint32_t)(3000000UL / n_faulted)
                : (uint32_t)((rx_stats.silent_corrupt * 1000000ULL) / n_faulted);

            uint32_t lost_acks = (rx_stats.frames_recv_ok > total_ok)
                ? (rx_stats.frames_recv_ok - total_ok) : 0UL;

            snprintf(csv_line, sizeof(csv_line),
                     "# ESP8266_RX_SEQ -> Committed:%lu | Missing_Seq:%lu (Gaps:%lu) | OutOfOrder:%lu | Dup:%lu | Lost_ACKs:%lu | UART_ORE:%lu | Max_Seq:%lu",
                     (unsigned long)rx_stats.frames_recv_ok,
                     (unsigned long)rx_seq_stats.seq_missing_frames,
                     (unsigned long)rx_seq_stats.seq_gaps,
                     (unsigned long)rx_seq_stats.out_of_order_count,
                     (unsigned long)rx_stats.duplicates,
                     (unsigned long)lost_acks,
                     (unsigned long)rx_seq_stats.uart_overruns,
                     (unsigned long)rx_seq_stats.max_seq_seen);
            UART_MONITOR.println(csv_line);

            snprintf(csv_line, sizeof(csv_line),
                     "# ESP8266_RX_DIAG -> Diag_Reject_Events:%lu (CRC16:%lu, Frame/COBS:%lu, Len:%lu, Sem:%lu)",
                     (unsigned long)diag_events,
                     (unsigned long)rx_stats.reject_crc,
                     (unsigned long)rx_stats.reject_framing,
                     (unsigned long)rx_stats.reject_len,
                     (unsigned long)rx_stats.reject_semantic);
            UART_MONITOR.println(csv_line);

            snprintf(csv_line, sizeof(csv_line),
                     "# ESP8266_RX_INTEGRITY -> Silent_Corrupt:%lu | Silent_Corrupt_95%%_Bound: %lu ppm over %lu faulted frames (%s)",
                     (unsigned long)rx_stats.silent_corrupt,
                     (unsigned long)silent_bound_ppm,
                     (unsigned long)n_faulted,
                     (rx_stats.silent_corrupt == 0) ? "3/N_faulted" : "Observed_Rate");
            UART_MONITOR.println(csv_line);

            snprintf(csv_line, sizeof(csv_line),
                     "# ESP8266_RX_CPU -> Decode Cycles at 80MHz (Min/Avg/Max): %lu / %lu / %lu | Max Byte Cyc: %lu",
                     (unsigned long)rx_stats.min_decode_cyc,
                     (unsigned long)rx_seq_stats.avg_decode_cyc,
                     (unsigned long)rx_seq_stats.max_decode_cyc,
                     (unsigned long)rx_seq_stats.max_byte_cyc);
            UART_MONITOR.println(csv_line);
            UART_MONITOR.println("# PER_MODE_SUMMARY:");
            for (uint8_t m = 0U; m < 10U; m++) {
                snprintf(csv_line, sizeof(csv_line),
                         "#   Mode %2u -> Sent:%lu | Rejected:%lu | Unexpected_ACK:%lu | Collateral:%lu",
                         (unsigned)(m + 1U),
                         (unsigned long)mode_sent[m],
                         (unsigned long)mode_rejected[m],
                         (unsigned long)mode_ok_ack[m],
                         (unsigned long)mode_collateral[m]);
                UART_MONITOR.println(csv_line);
            }
            UART_MONITOR.println("# NOTE_LATENCY -> Measured RTT includes ESP32 UART RX FIFO/idle-timeout latency (shared platform delay); use ESP32 GPIO4 + ESP8266 D1 (GPIO5) for one-way isolation.");
            UART_MONITOR.println("# NOTE_R24_PARITY -> BAVA uses native 1-byte status BAVA_WRITE_ACK (8B wire); baselines without native ACK require an equal-reply app ACK.");
        } else {
            snprintf(csv_line, sizeof(csv_line),
                     "# ESP8266_RX -> Warning: Syntactic receiver stats report unacknowledged (RX_STATS=%u, SEQ_STATS=%u).",
                     stats_received ? 1U : 0U,
                     seq_received ? 1U : 0U);
            UART_MONITOR.println(csv_line);
        }

        run_rq2_semantic_campaign();

        UART_MONITOR.println("==========================================================================================================");
        UART_MONITOR.println("[FINISHED] All syntactic and RQ2 semantic benchmark windows completed.");
    }
}