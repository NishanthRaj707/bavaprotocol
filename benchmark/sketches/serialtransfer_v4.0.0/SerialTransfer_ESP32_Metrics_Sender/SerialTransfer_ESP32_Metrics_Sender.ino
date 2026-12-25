/**
 * @file SerialTransfer_ESP32_Metrics_Sender.ino
 * @brief Benchmark Master for SerialTransfer Library (ESP32 DevKit V1 -> ESP8266 Slave)
 *
 * Architecture & Positioning:
 *  - Positioning: PowerBroker2's SerialTransfer (v4.0.0: START 0x7E | ID | LEN | PAYLOAD | CRC-8)
 *    unmodified, evaluated under strict experimental parity with BAVA v2.2.0 (bava_test_outputlog.txt).
 *  - Transport: Hardware UART @ 921,600 baud (ESP32 GPIO 16 RX / GPIO 17 TX <->
 *    ESP8266 UART0 swapped D7/GPIO 13 RX / D8/GPIO 15 TX).
 *  - Monitoring: Single unified USB Serial @ 115,200 baud on ESP32 (pure integer-formatted CSV;
 *    ESP8266 telemetry fetched remotely via PKT_ID_REQ_STATS so only one log is needed).
 *  - Latency Pulse Pin: ESP32 GPIO 4 + ESP8266 D1 (GPIO 5) for external logic analyzer verification.
 *
 * Parity & Integrity Guarantees:
 *  - FaultInjectingStream wraps UART_DATALINK so SerialTransfer's partial Stream::write() calls
 *    assemble cleanly into one frame before wire-level fault injection (Modes 1-10) and I/O timing.
 *  - Mode 1 corrupts wire_buf[0] (START_BYTE 0x7E); Mode 4 corrupts wire_buf[len-1] (CRC-8);
 *    Mode 8 inserts ~25% spurious 0x81/START_BYTE delimiters.
 *  - Rule R24 equal-reply 1-byte status ACK (PKT_ID_ACK, 5B wire) synthesized on ESP8266.
 *  - 20-ACK startup warm-up gate, O(n log n) iterative heapsort, deferred anomaly traps,
 *    per-mode breakdown, and 4,000-frame RQ2 semantic suite matching BAVA v2.2.0 (bava_test_outputlog.txt).
 */

#include <Arduino.h>
#include <SerialTransfer.h>
#include <string.h>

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
#define TX_TIMEOUT_MS           25UL
#define WAIT_GUARD_MS           45UL
#define WINDOW_SIZE             1000
#define BENCHMARK_TOTAL_FRAMES  100000UL
#define FAULT_EVERY_N_FRAMES    75UL
#define PRNG_SEED_INIT          0xBAFA2026UL
#define WARMUP_REQUIRED_ACKS    20
#define RQ2_CASES_PER_MODE      1000UL
#define SEQ_SYNTAX_DONE         0xFFFFFFFEUL
#define SEQ_END_OF_RUN          0xFFFFFFFFUL

#define PKT_ID_ACK              0x04
#define PKT_ID_BENCHMARK        0x05
#define PKT_ID_RX_STATS         0x06
#define PKT_ID_RO_0             0x07
#define PKT_ID_RQ2_STATS        0x08
#define PKT_ID_RO_1             0x09
#define PKT_ID_RO_2             0x0A
#define PKT_ID_RO_3             0x0B
#define PKT_ID_SEQ_STATS        0x0C
#define PKT_ID_REQ_STATS        0x0D

// ---------------------------------------------------------------------------
// Data Payloads (Identical to BAVA v2.2.0 Parity Spec)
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
static SerialTransfer transfer;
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
static uint32_t total_inj_collateral = 0;
static uint32_t total_unexplained_clean_losses = 0;
static uint32_t total_stale_acks_ignored = 0;
static uint8_t  prev_inj_mode = 0;
static uint64_t win_active_rtt_sum_us = 0;
static uint64_t win_encode_cycles_sum = 0;

static uint32_t rtt_samples[WINDOW_SIZE];
static uint32_t lost_seq_log[32];
static uint8_t  lost_seq_count = 0;

static AnomalyRecord anomaly_log[16];
static uint8_t       anomaly_count = 0;

static uint32_t mode_sent[10];
static uint32_t mode_ok_ack[10];
static uint32_t mode_rejected[10];
static uint32_t mode_collateral[10];

static char csv_line[320];
static char lost_str[64];
static uint8_t wire_buf[308];

static volatile uint32_t tx_io_cycles = 0;
static volatile uint8_t  fault_mode = 0;
static volatile uint8_t  last_inj_mode = 0;
static volatile uint16_t last_inj_size = 0;
static volatile bool     curr_frame_injected = false;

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
 * @brief Static-memory Stream wrapper buffering SerialTransfer's split write() calls
 *        into a single contiguous frame before optional wire-level fault injection and I/O timing.
 */
class FaultInjectingStream : public Stream {
public:
    /**
     * @brief Constructs a FaultInjectingStream bound to an underlying HardwareSerial port.
     * @param underlying HardwareSerial datalink interface.
     */
    explicit FaultInjectingStream(HardwareSerial &underlying)
        : _uart(underlying), _frame_len(0), _rx_counter(NULL) {}

    /**
     * @brief Attaches or clears an optional RX byte counter (used during warmup).
     * @param counter_ptr Pointer to uint32_t byte counter, or NULL to disable counting.
     */
    void setRxCounter(uint32_t *counter_ptr) { _rx_counter = counter_ptr; }

    /**
     * @brief Buffers a single outgoing byte from SerialTransfer::sendData().
     * @param b Outgoing wire byte.
     * @return 1 if buffered, 0 if static frame buffer is full.
     */
    size_t write(uint8_t b) override {
        if (_frame_len < sizeof(_frame_buf)) {
            _frame_buf[_frame_len++] = b;
            return 1U;
        }
        return 0U;
    }

    /**
     * @brief Buffers a block of outgoing bytes from SerialTransfer::sendData().
     * @param buffer Pointer to byte array.
     * @param size   Requested byte count.
     * @return Number of bytes copied into the static frame buffer.
     */
    size_t write(const uint8_t *buffer, size_t size) override {
        if (buffer == NULL || size == 0U) return 0U;
        size_t avail = sizeof(_frame_buf) - _frame_len;
        size_t to_copy = (size < avail) ? size : avail;
        if (to_copy > 0U) {
            memcpy(_frame_buf + _frame_len, buffer, to_copy);
            _frame_len = (uint16_t)(_frame_len + to_copy);
        }
        return to_copy;
    }

    /**
     * @brief Returns number of unread bytes available from the underlying UART RX buffer.
     * @return Byte count available to read.
     */
    int available() override { return _uart.available(); }

    /**
     * @brief Reads one byte from the underlying UART RX buffer and updates optional RX counter.
     * @return Byte value (0..255), or -1 if empty.
     */
    int read() override {
        int c = _uart.read();
        if (c >= 0 && _rx_counter != NULL) {
            (*_rx_counter)++;
        }
        return c;
    }

    /**
     * @brief Peeks the next byte from the underlying UART RX buffer without consuming it.
     * @return Byte value (0..255), or -1 if empty.
     */
    int peek() override { return _uart.peek(); }

    /**
     * @brief Flushes the underlying UART TX stream.
     */
    void flush() override { _uart.flush(); }

    /**
     * @brief Resets the staged outgoing frame buffer length to zero.
     */
    void resetFrameBuffer() { _frame_len = 0U; }

    /**
     * @brief Applies armed wire fault mode (1..10) to the staged frame, writes it once to
     *        UART_DATALINK while timing tx_io_cycles, and clears the staged buffer.
     * @return Number of physical bytes transmitted on the wire.
     */
    uint16_t flushFrame() {
        uint16_t size = _frame_len;
        _frame_len = 0U;
        if (size == 0U) return 0U;

        const uint8_t *out_ptr = _frame_buf;
        uint16_t out_size = size;

        // ==================== [FAULT_INJECTION_HOOK] ====================
        uint8_t active_mode = fault_mode;
        fault_mode = 0;

        if (active_mode != 0U && size >= 6U && (size + 4U) <= sizeof(wire_buf)) {
            memcpy(wire_buf, _frame_buf, size);
            switch (active_mode) {
                case 1:
                    wire_buf[0] ^= 0xFFU; // Mode 1: Corrupt START_BYTE (0x7E)
                    break;
                case 2:
                    wire_buf[size / 2U] ^= 0x03U; // Mode 2: 2-bit mid-payload flip
                    break;
                case 3:
                    out_size = (uint16_t)((size / 2U) + 1U);
                    wire_buf[out_size - 1U] = 0x81U; // Mode 3: Premature truncation
                    break;
                case 4:
                    wire_buf[size - 1U] ^= 0xAAU; // Mode 4: Corrupt trailing CRC-8 byte (v4.0.0)
                    break;
                case 5:
                    // Mode 5: Trailing delimiter/postamble slot forced to 0xFF (flip if already 0xFF)
                    wire_buf[out_size - 1U] = (wire_buf[out_size - 1U] == 0xFFU) ? 0x00U : 0xFFU;
                    break;
                case 6: {
                    // Mode 6: Random single-bit flip anywhere in 0..size-2
                    uint32_t r = next_xorshift32();
                    uint16_t idx = (uint16_t)(r % (size - 1U));
                    wire_buf[idx] ^= (uint8_t)(1U << ((r >> 16) & 7U));
                    break;
                }
                case 7: {
                    // Mode 7: Random byte drop in 0..size-2
                    uint16_t drop_idx = (uint16_t)(next_xorshift32() % (size - 1U));
                    for (uint16_t k = drop_idx; k < (size - 1U); k++) {
                        wire_buf[k] = wire_buf[k + 1U];
                    }
                    out_size = (uint16_t)(size - 1U);
                    break;
                }
                case 8: {
                    // Mode 8: Random byte insert in 0..size-2 (~25% spurious 0x81 delimiter, else non-0x7E/0x81)
                    uint32_t r = next_xorshift32();
                    uint16_t ins_idx = (uint16_t)(r % (size - 1U));
                    for (uint16_t k = size; k > ins_idx; k--) {
                        wire_buf[k] = wire_buf[k - 1U];
                    }
                    uint8_t ins_byte = ((r >> 24) & 0x03U) == 0U
                        ? 0x81U
                        : (uint8_t)(((r >> 8) & 0xFEU) | 0x01U);
                    if (((r >> 24) & 0x03U) != 0U && ins_byte == 0x81U) {
                        ins_byte = 0x83U;
                    }
                    wire_buf[ins_idx] = ins_byte;
                    out_size = (uint16_t)(size + 1U);
                    break;
                }
                case 9: {
                    // Mode 9: 1-3 byte non-delimiter noise prefix before frame (never 0x7E)
                    uint32_t r = next_xorshift32();
                    uint16_t prefix = (uint16_t)(1U + (r % 3U));
                    memmove(wire_buf + prefix, _frame_buf, size);
                    for (uint16_t k = 0; k < prefix; k++) {
                        wire_buf[k] = (uint8_t)(((next_xorshift32() >> 8) & 0xFEU) | 0x01U);
                    }
                    out_size = (uint16_t)(size + prefix);
                    break;
                }
                case 10: {
                    // Mode 10: Seeded 3-to-5 byte contiguous burst in 0..size-1 (including CRC-8)
                    uint32_t r = next_xorshift32();
                    uint16_t burst_len = (uint16_t)(3U + (r % 3U));
                    uint16_t max_start = (size > burst_len) ? (uint16_t)(size - burst_len + 1U) : 1U;
                    uint16_t start_idx = (uint16_t)(r % max_start);
                    for (uint16_t k = 0; k < burst_len; k++) {
                        uint8_t mask = (uint8_t)(((next_xorshift32() >> 8) & 0xFEU) | 0x01U);
                        wire_buf[start_idx + k] ^= mask;
                    }
                    break;
                }
                default:
                    break;
            }

            if (out_size != size || memcmp(wire_buf, _frame_buf, size) != 0) {
                curr_frame_injected = true;
                last_inj_mode = active_mode;
                last_inj_size = out_size;
                win_actual_inj++;
                total_actual_inj++;
            }
            out_ptr = wire_buf;
        }

        uint32_t io_start = ESP.getCycleCount();
        _uart.write(out_ptr, out_size);
        tx_io_cycles = ESP.getCycleCount() - io_start;
        return out_size;
    }

private:
    HardwareSerial &_uart;
    uint8_t         _frame_buf[300];
    uint16_t        _frame_len;
    uint32_t       *_rx_counter;
};

static FaultInjectingStream fault_stream(UART_DATALINK);

/**
 * @brief Sorts an array of uint32_t RTT samples in ascending order via iterative O(n log n) heapsort.
 * @param arr Pointer to uint32_t array.
 * @param n   Number of elements to sort.
 */
static void heapsort_u32_array(uint32_t *arr, uint32_t n) {
    if (n < 2U) return;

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
 * @brief Waits for a 1-byte application ACK (PKT_ID_ACK, status == 0x00) within timeout_ms.
 * @param timeout_ms Maximum wait time in milliseconds.
 * @return True if valid PKT_ID_ACK (0x00) arrived before timeout_ms.
 */
static bool wait_for_ack(uint32_t timeout_ms) {
    uint32_t t0_us = micros();
    uint32_t limit_us = timeout_ms * 1000UL;
    while ((uint32_t)(micros() - t0_us) < limit_us) {
        while (UART_DATALINK.available()) {
            uint8_t b = (uint8_t)UART_DATALINK.read();
            if (transfer.packet.parse(b, true) > 0 || transfer.packet.status == NEW_DATA) {
                if (transfer.packet.currentPacketID() == PKT_ID_ACK && transfer.packet.bytesRead == 1U) {
                    uint8_t ack_st = 0xFFU;
                    transfer.rxObj(ack_st, 0);
                    if (ack_st == 0x00U) {
                        return true;
                    }
                }
            }
        }
        if ((uint32_t)(micros() - t0_us) > 2000UL) {
            yield();
        }
    }
    return false;
}

/**
 * @brief Executes the 20-ACK startup warm-up gate (seq_num=0, telemetry[0]=current_run_id)
 *        with zero raw RX echo and diagnostic timeout reporting.
 */
static void run_warmup_gate() {
    UART_MONITOR.print("[WARMUP] Synchronizing link for RUN_ID=0x");
    UART_MONITOR.println((unsigned long)current_run_id, HEX);
    uint8_t consecutive_ok = 0;
    uint32_t warmup_start = millis();
    uint32_t warmup_rx_bytes = 0;
    uint32_t warmup_timeouts = 0;
    uint32_t warmup_crc_errs = 0;

    while (consecutive_ok < WARMUP_REQUIRED_ACKS && (millis() - warmup_start < 15000UL)) {
        populate_payload(tx_payload, 0);
        fault_mode = 0;
        curr_frame_injected = false;

        while (UART_DATALINK.available()) {
            warmup_rx_bytes++;
            (void)UART_DATALINK.read();
        }
        transfer.packet.reset();

        fault_stream.resetFrameBuffer();
        transfer.txObj(tx_payload, 0);
        transfer.sendData(sizeof(TestPayload), PKT_ID_BENCHMARK);
        (void)fault_stream.flushFrame();

        uint32_t t0_us = micros();
        bool got_ack = false;
        while ((uint32_t)(micros() - t0_us) < (WAIT_GUARD_MS * 1000UL)) {
            while (UART_DATALINK.available()) {
                warmup_rx_bytes++;
                uint8_t b = (uint8_t)UART_DATALINK.read();
                if (transfer.packet.parse(b, true) > 0 || transfer.packet.status == NEW_DATA) {
                    if (transfer.packet.currentPacketID() == PKT_ID_ACK && transfer.packet.bytesRead == 1U) {
                        uint8_t rx_ack_tag = 0xFFU;
                        transfer.rxObj(rx_ack_tag, 0);
                        if (rx_ack_tag == 0x00U) {
                            got_ack = true;
                            break;
                        } else {
                            total_stale_acks_ignored++;
                        }
                    }
                } else if (transfer.packet.status == CRC_ERROR) {
                    warmup_crc_errs++;
                }
            }
            if (got_ack) break;
            if ((uint32_t)(micros() - t0_us) > 2000UL) yield();
        }

        if (got_ack) {
            consecutive_ok++;
        } else {
            warmup_timeouts++;
            consecutive_ok = 0;
            transfer.packet.reset();
        }
        delay(5);
    }

    if (consecutive_ok >= WARMUP_REQUIRED_ACKS) {
        UART_MONITOR.println("[WARMUP] Link verified: 20 consecutive valid ACKs received.");
    } else {
        snprintf(csv_line, sizeof(csv_line),
                 "[WARMUP] Warning: Warm-up gate timed out (RX_Bytes=%lu, Timeouts=%lu, CRC_Errs=%lu). Proceeding with caution.",
                 (unsigned long)warmup_rx_bytes,
                 (unsigned long)warmup_timeouts,
                 (unsigned long)warmup_crc_errs);
        UART_MONITOR.println(csv_line);
    }
}

/**
 * @brief Queries a remote stats struct from ESP8266 using PKT_ID_REQ_STATS with 3 retries.
 * @param var_id Target stats packet ID (PKT_ID_RX_STATS, PKT_ID_SEQ_STATS, or PKT_ID_RQ2_STATS).
 * @param dest   Destination buffer on ESP32.
 * @param len    Exact expected payload length in bytes.
 * @return True if the matching packet arrived intact within WAIT_GUARD_MS.
 */
static bool fetch_remote_var(uint8_t var_id, void *dest, uint8_t len) {
    for (uint8_t attempt = 0U; attempt < 3U; attempt++) {
        while (UART_DATALINK.available()) {
            (void)UART_DATALINK.read();
        }
        transfer.packet.reset();

        fault_mode = 0;
        curr_frame_injected = false;
        fault_stream.resetFrameBuffer();
        transfer.txObj(var_id, 0);
        transfer.sendData(1U, PKT_ID_REQ_STATS);
        (void)fault_stream.flushFrame();

        uint32_t t0 = millis();
        while ((uint32_t)(millis() - t0) < WAIT_GUARD_MS) {
            while (UART_DATALINK.available()) {
                uint8_t b = (uint8_t)UART_DATALINK.read();
                if (transfer.packet.parse(b, true) > 0 || transfer.packet.status == NEW_DATA) {
                    if (transfer.packet.currentPacketID() == var_id &&
                        transfer.packet.bytesRead == len) {
                        memcpy(dest, transfer.packet.rxBuff, len);
                        return true;
                    }
                }
            }
            yield();
        }
        delay(15);
    }
    return false;
}

/**
 * @brief Executes the 4,000-frame RQ2 semantic campaign (1,000 per mode) against unmodified
 *        SerialTransfer on ESP8266 to measure library-level vs application-level enforcement.
 */
static void run_rq2_semantic_campaign() {
    uint32_t rq2_ok_acks = 0;
    uint32_t rq2_timeouts = 0;
    uint32_t rq2_oversize_silent_drop = 0;
    uint32_t rq2_oversize_reply = 0;
    uint8_t  rq2_timeout_logs = 0;

    static const uint8_t RO_IDS[4]   = {PKT_ID_RO_0, PKT_ID_RO_1, PKT_ID_RO_2, PKT_ID_RO_3};
    static const uint8_t RO_SIZES[4] = {1U, 4U, 8U, 16U};
    uint8_t ro_attack_buf[16];
    for (uint8_t k = 0; k < 16; k++) ro_attack_buf[k] = (uint8_t)(0x11U + k);

    UART_MONITOR.println("==========================================================================================================");
    UART_MONITOR.println("[RQ2] Starting 4,000-frame Semantic Fault Campaign (1,000 per mode; diverse IDs, sizes, RO slots)...");

    // Sub-test 1: 1,000 frames across unregistered IDs (0x10..0xFF skipping 0x04..0x0D) and sizes 1..32
    for (uint32_t i = 0; i < RQ2_CASES_PER_MODE; i++) {
        uint8_t unreg_id = (uint8_t)((0x10U + i) & 0xFFU);
        if (unreg_id >= 0x04U && unreg_id <= 0x0DU) unreg_id = (uint8_t)(0x80U + (i & 0x7FU));
        uint8_t send_len = (uint8_t)(1U + (i % 32U));

        while (UART_DATALINK.available()) (void)UART_DATALINK.read();
        transfer.packet.reset();
        populate_payload(tx_payload, i + 1);
        fault_mode = 0;
        curr_frame_injected = false;

        fault_stream.resetFrameBuffer();
        transfer.txObj(tx_payload, 0, send_len);
        transfer.sendData(send_len, unreg_id);
        (void)fault_stream.flushFrame();

        if (wait_for_ack(WAIT_GUARD_MS)) {
            rq2_ok_acks++;
        } else {
            rq2_timeouts++;
            if (rq2_timeout_logs < 8U) {
                rq2_timeout_logs++;
                snprintf(csv_line, sizeof(csv_line),
                         "#   [RQ2_TIMEOUT] subtest=1 iter=%lu id=0x%02X len=%u",
                         (unsigned long)i, (unsigned)unreg_id, (unsigned)send_len);
                UART_MONITOR.println(csv_line);
            }
        }
    }

    // Sub-test 2: 1,000 frames targeting PKT_ID_BENCHMARK (0x05, 32B) with wrong lengths 0..31
    for (uint32_t i = 0; i < RQ2_CASES_PER_MODE; i++) {
        uint8_t wrong_len = (uint8_t)(i % 32U);
        while (UART_DATALINK.available()) (void)UART_DATALINK.read();
        transfer.packet.reset();
        populate_payload(tx_payload, i + 1);
        fault_mode = 0;
        curr_frame_injected = false;

        fault_stream.resetFrameBuffer();
        transfer.txObj(tx_payload, 0, wrong_len);
        transfer.sendData(wrong_len, PKT_ID_BENCHMARK);
        (void)fault_stream.flushFrame();

        if (wait_for_ack(WAIT_GUARD_MS)) {
            rq2_ok_acks++;
        } else {
            rq2_timeouts++;
            if (rq2_timeout_logs < 8U) {
                rq2_timeout_logs++;
                snprintf(csv_line, sizeof(csv_line),
                         "#   [RQ2_TIMEOUT] subtest=2 iter=%lu id=0x%02X len=%u",
                         (unsigned long)i, (unsigned)PKT_ID_BENCHMARK, (unsigned)wrong_len);
                UART_MONITOR.println(csv_line);
            }
        }
    }

    // Sub-test 3: 1,000 frames targeting 4 read-only guard slots (0x07, 0x09, 0x0A, 0x0B)
    for (uint32_t i = 0; i < RQ2_CASES_PER_MODE; i++) {
        uint8_t slot = (uint8_t)(i % 4U);
        while (UART_DATALINK.available()) (void)UART_DATALINK.read();
        transfer.packet.reset();
        fault_mode = 0;
        curr_frame_injected = false;

        fault_stream.resetFrameBuffer();
        transfer.txObj(ro_attack_buf, 0, RO_SIZES[slot]);
        transfer.sendData(RO_SIZES[slot], RO_IDS[slot]);
        (void)fault_stream.flushFrame();

        if (wait_for_ack(WAIT_GUARD_MS)) {
            rq2_ok_acks++;
        } else {
            rq2_timeouts++;
            if (rq2_timeout_logs < 8U) {
                rq2_timeout_logs++;
                snprintf(csv_line, sizeof(csv_line),
                         "#   [RQ2_TIMEOUT] subtest=3 iter=%lu id=0x%02X len=%u",
                         (unsigned long)i, (unsigned)RO_IDS[slot], (unsigned)RO_SIZES[slot]);
                UART_MONITOR.println(csv_line);
            }
        }
    }

    // Sub-test 4: 1,000 frames targeting PKT_ID_BENCHMARK with oversize lengths (33..64 > 32B)
    uint8_t oversize_buf[64];
    for (uint8_t k = 0; k < 64; k++) oversize_buf[k] = (uint8_t)(0x30U + (k & 0x1FU));

    for (uint32_t i = 0; i < RQ2_CASES_PER_MODE; i++) {
        uint8_t oversize_len = (uint8_t)(33U + (i % 32U));
        while (UART_DATALINK.available()) (void)UART_DATALINK.read();
        transfer.packet.reset();
        fault_mode = 0;
        curr_frame_injected = false;

        fault_stream.resetFrameBuffer();
        memcpy(transfer.packet.txBuff, oversize_buf, oversize_len);
        transfer.sendData(oversize_len, PKT_ID_BENCHMARK);
        (void)fault_stream.flushFrame();

        uint32_t t0 = micros();
        uint16_t rx_bytes_seen = 0;
        while ((uint32_t)(micros() - t0) < 3000UL) {
            while (UART_DATALINK.available()) {
                (void)UART_DATALINK.read();
                rx_bytes_seen++;
            }
        }
        if (rx_bytes_seen > 0U) rq2_oversize_reply++;
        else rq2_oversize_silent_drop++;
    }

    while (UART_DATALINK.available()) (void)UART_DATALINK.read();
    transfer.packet.reset();
    populate_payload(tx_payload, SEQ_END_OF_RUN);
    fault_mode = 0;
    curr_frame_injected = false;
    fault_stream.resetFrameBuffer();
    transfer.txObj(tx_payload, 0);
    transfer.sendData(sizeof(TestPayload), PKT_ID_BENCHMARK);
    (void)fault_stream.flushFrame();
    (void)wait_for_ack(WAIT_GUARD_MS);
    delay(20);

    bool rq2_stats_ok = fetch_remote_var(PKT_ID_RQ2_STATS, &rx_rq2_stats, sizeof(rx_rq2_stats));

    uint32_t tx_total_checked = rq2_ok_acks + rq2_timeouts + rq2_oversize_silent_drop + rq2_oversize_reply;

    snprintf(csv_line, sizeof(csv_line),
             "# RQ2_SEMANTIC_GATE_REPORT -> Total:%lu | OK_ACK:%lu | NOT_FOUND:0 | SIZE:0 | RO:0 | TIMEOUT:%lu | OTHER:0 | OVERSIZE_DROP:%lu | OVERSIZE_REPLY:%lu",
             (unsigned long)tx_total_checked,
             (unsigned long)rq2_ok_acks,
             (unsigned long)rq2_timeouts,
             (unsigned long)rq2_oversize_silent_drop,
             (unsigned long)rq2_oversize_reply);
    UART_MONITOR.println(csv_line);

    if (rq2_stats_ok) {
        uint32_t total_accepted_by_lib = rx_rq2_stats.unauthorized_commits;
        uint32_t rq2_bound_ppm = (total_accepted_by_lib == 0U)
            ? (uint32_t)(3000000UL / (4UL * RQ2_CASES_PER_MODE))
            : (uint32_t)((total_accepted_by_lib * 1000000ULL) / (4UL * RQ2_CASES_PER_MODE));
        snprintf(csv_line, sizeof(csv_line),
                 "# RQ2_ESP8266_RX -> Sem_Reject:%lu | Len_Reject:%lu | Lib_Accepted_Unfiltered:%lu | All_4_RO_Intact:%s | Unfiltered_Rate:%lu ppm",
                 (unsigned long)rx_rq2_stats.reject_semantic,
                 (unsigned long)rx_rq2_stats.reject_len,
                 (unsigned long)total_accepted_by_lib,
                 rx_rq2_stats.ro_buffers_intact ? "YES" : "NO",
                 (unsigned long)rq2_bound_ppm);
        UART_MONITOR.println(csv_line);
    } else {
        UART_MONITOR.println("# RQ2_ESP8266_RX -> Warning: RQ2 receiver report unacknowledged.");
    }
    UART_MONITOR.println("# NOTE_RQ2 -> SerialTransfer is a framing library; ID/size/RO enforcement is left to application code.");
}

/**
 * @brief Arduino setup routine: initializes UARTs, FaultInjectingStream, SerialTransfer,
 *        generates RUN_ID, runs 20-ACK warm-up gate, and records baselines + config header.
 */
void setup() {
    pinMode(PIN_LATENCY_GPIO, OUTPUT);
    digitalWrite(PIN_LATENCY_GPIO, LOW);

    UART_MONITOR.begin(BAUD_MONITOR);
    while (!UART_MONITOR && millis() < 2000);
    UART_MONITOR.println("\n==========================================================================================================");
    UART_MONITOR.println(" SerialTransfer v4.0.0 - Unified Benchmark Master (ESP32 -> ESP8266)");
    UART_MONITOR.println("==========================================================================================================");
    UART_MONITOR.println("[INIT] 1/4 Monitor UART initialized at 115,200 baud (single unified log).");

    UART_DATALINK.setRxBufferSize(1024);
    UART_DATALINK.begin(BAUD_DATALINK, SERIAL_8N1, PIN_DATALINK_RX, PIN_DATALINK_TX);
    while (UART_DATALINK.available()) { (void)UART_DATALINK.read(); }
    UART_MONITOR.println("[INIT] 2/4 Datalink UART initialized at 921,600 baud (ESP32 GPIO16/17 <-> ESP8266 D7/D8).");

    current_run_id = (uint32_t)(esp_random() | 1UL);

    transfer.begin(fault_stream, false);
    UART_MONITOR.println("[INIT] 3/4 SerialTransfer initialized with FaultInjectingStream wrapper (debug=false).");
    UART_MONITOR.println("[INIT] 4/4 Payloads & IDs configured (0x04 ACK, 0x05 DATA, 0x06/0x08/0x0C/0x0D STATS).");

    // Pre-warm snprintf before baseline heap capture
    snprintf(csv_line, sizeof(csv_line), "%lu,%lu,%s", 1000UL, 2000UL, "WARMUP");

    run_warmup_gate();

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
    total_inj_collateral = 0;
    total_unexplained_clean_losses = 0;
    total_stale_acks_ignored = 0;
    prev_inj_mode = 0;
    win_active_rtt_sum_us = 0;
    win_encode_cycles_sum = 0;
    lost_seq_count = 0;
    anomaly_count = 0;
    memset(mode_sent, 0, sizeof(mode_sent));
    memset(mode_ok_ack, 0, sizeof(mode_ok_ack));
    memset(mode_rejected, 0, sizeof(mode_rejected));
    memset(mode_collateral, 0, sizeof(mode_collateral));

    UART_MONITOR.println("==========================================================================================================");
    UART_MONITOR.print("# STATIC_RAM_BYTES: sizeof(SerialTransfer) = ");
    UART_MONITOR.println((unsigned long)sizeof(SerialTransfer));
    UART_MONITOR.print("# BASELINE_FREE_HEAP_BYTES: ");
    UART_MONITOR.println((unsigned long)baseline_free_heap);
    snprintf(csv_line, sizeof(csv_line),
             "# CONFIG -> LIBRARY:SerialTransfer_v4.0.0 | BAUD:%lu | TOTAL_FRAMES:%lu | FAULT_EVERY:%lu | FAULT_MODES:10 | M1_IDX:0(START_BYTE) | M4_IDX:len-1(CRC8) | PRNG_SEED:0x%08lX | TX_TIMEOUT_MS:%lu | WAIT_GUARD_MS:%lu | RX_MCU:ESP8266_80MHz",
             (unsigned long)BAUD_DATALINK,
             (unsigned long)BENCHMARK_TOTAL_FRAMES,
             (unsigned long)FAULT_EVERY_N_FRAMES,
             (unsigned long)PRNG_SEED_INIT,
             (unsigned long)TX_TIMEOUT_MS,
             (unsigned long)WAIT_GUARD_MS);
    UART_MONITOR.println(csv_line);
    UART_MONITOR.println("==========================================================================================================");
    UART_MONITOR.println("Sent,Win_OK,Win_Lost,Actual_Inj,Min_us,p50_us,Avg_us,p95_us,p99_us,Max_us,Act_Bps,Net_Bps,Pure_Enc_Cyc,Heap_Delta,Stack_Free_B,Unexplained_Seq");
}

static uint32_t window_start_us = 0;
static bool benchmark_completed = false;

/**
 * @brief Main Arduino benchmark loop: runs 100,000 frames with 10 syntactic wire fault modes,
 *        prints O(n log n) heapsorted CSV windows, retrieves ESP8266 stats, and runs RQ2 suite.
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
    tx_io_cycles = 0;

    while (UART_DATALINK.available()) {
        (void)UART_DATALINK.read();
    }
    transfer.packet.reset();
    fault_stream.resetFrameBuffer();

    const uint8_t expected_ack_tag = (uint8_t)(seq & 0xFFU);

    // ==================== [TIMED_SECTION_START: RTT & CYCLE PROFILING] ====================
    digitalWrite(PIN_LATENCY_GPIO, HIGH);
    uint32_t t_start_us = micros();
    uint32_t c_start = ESP.getCycleCount();

    transfer.txObj(tx_payload, 0);
    transfer.sendData(sizeof(TestPayload), PKT_ID_BENCHMARK);
    (void)fault_stream.flushFrame();

    uint32_t total_send_cycles = ESP.getCycleCount() - c_start;
    uint32_t pure_encode_cycles = (total_send_cycles > tx_io_cycles) ? (total_send_cycles - tx_io_cycles) : total_send_cycles;

    bool got_valid_ack = false;
    while ((uint32_t)(micros() - t_start_us) < (TX_TIMEOUT_MS * 1000UL)) {
        while (UART_DATALINK.available()) {
            uint8_t b = (uint8_t)UART_DATALINK.read();
            if (transfer.packet.parse(b, true) > 0 || transfer.packet.status == NEW_DATA) {
                if (transfer.packet.currentPacketID() == PKT_ID_ACK && transfer.packet.bytesRead == 1U) {
                    uint8_t rx_ack_tag = 0xFFU;
                    transfer.rxObj(rx_ack_tag, 0);
                    if (rx_ack_tag == expected_ack_tag) {
                        got_valid_ack = true;
                        break;
                    } else {
                        total_stale_acks_ignored++;
                    }
                }
            }
        }
        if (got_valid_ack) {
            break;
        }
        if ((uint32_t)(micros() - t_start_us) > 2000UL) {
            yield();
        }
    }

    uint32_t rtt_us = micros() - t_start_us;
    digitalWrite(PIN_LATENCY_GPIO, LOW);
    // ==================== [TIMED_SECTION_END] ====================

    if (!got_valid_ack) {
        transfer.packet.reset();
        while (UART_DATALINK.available()) {
            (void)UART_DATALINK.read();
        }
    }

    total_sent++;
    win_sent++;
    win_encode_cycles_sum += pure_encode_cycles;

    // Buffer non-Mode-9 anomaly traps (e.g., CRC-8 escapes) in RAM to prevent observer effects
    if (curr_frame_injected && got_valid_ack && last_inj_mode != 9U) {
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
            if (prev_inj_mode >= 1U && prev_inj_mode <= 10U) {
                mode_collateral[prev_inj_mode - 1U]++;
                total_inj_collateral++;
                if (prev_inj_mode == 5U) {
                    total_mode5_collateral++;
                }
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

    prev_inj_mode = curr_frame_injected ? last_inj_mode : 0U;
    seq++;

    if (total_sent >= BENCHMARK_TOTAL_FRAMES) {
        benchmark_completed = true;
        delay(100);

        UART_MONITOR.println("==========================================================================================================");
        UART_MONITOR.println("[COMPLETION] Syntactic run completed. Querying ESP8266 Receiver via PKT_ID_REQ_STATS...");

        while (UART_DATALINK.available()) (void)UART_DATALINK.read();
        transfer.packet.reset();
        populate_payload(tx_payload, SEQ_SYNTAX_DONE);
        fault_mode = 0;
        curr_frame_injected = false;
        fault_stream.resetFrameBuffer();
        transfer.txObj(tx_payload, 0);
        transfer.sendData(sizeof(TestPayload), PKT_ID_BENCHMARK);
        (void)fault_stream.flushFrame();
        (void)wait_for_ack(WAIT_GUARD_MS);
        delay(20);

        bool stats_received = fetch_remote_var(PKT_ID_RX_STATS, &rx_stats, sizeof(rx_stats));
        delay(15);
        bool seq_received   = fetch_remote_var(PKT_ID_SEQ_STATS, &rx_seq_stats, sizeof(rx_seq_stats));

        UART_MONITOR.println("==========================================================================================================");
        UART_MONITOR.println(" SerialTransfer v4.0.0 - ESP8266 Receiver Final Validation & Metrics Report");
        UART_MONITOR.println("==========================================================================================================");

        if (anomaly_count > 0) {
            snprintf(csv_line, sizeof(csv_line),
                     "# ANOMALY_SUMMARY -> Non_Mode9_Unexpected_ACKs:%u (verify against RX Silent_Corrupt for true CRC-8 escapes)",
                     (unsigned)anomaly_count);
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
        uint32_t total_clean_lost = total_inj_collateral + total_unexplained_clean_losses;
        uint32_t total_clean_loss_ppm = (uint32_t)((total_clean_lost * 1000000ULL) / total_clean_sent);

        uint32_t n_clean_unmasked = (total_clean_sent > total_inj_collateral)
            ? (total_clean_sent - total_inj_collateral) : 1UL;
        uint32_t unmasked_clean_bound_ppm = (total_unexplained_clean_losses == 0)
            ? (uint32_t)(3000000UL / n_clean_unmasked)
            : (uint32_t)((total_unexplained_clean_losses * 1000000ULL) / n_clean_unmasked);

        snprintf(csv_line, sizeof(csv_line),
                 "# ESP32_TX -> Total_Sent:%lu | OK_ACKs:%lu | Fault_Injected:%lu | Total_Clean_Sent:%lu | Total_Clean_Loss_ppm:%lu | Unmasked_Clean:%lu | Inj_Collateral:%lu (Mode5:%lu) | Unexplained_Clean:%lu | Unmasked_Clean_95%%_Bound: %lu ppm (%s) | Stale_ACKs_Ignored:%lu",
                 (unsigned long)total_sent,
                 (unsigned long)total_ok,
                 (unsigned long)total_actual_inj,
                 (unsigned long)total_clean_sent,
                 (unsigned long)total_clean_loss_ppm,
                 (unsigned long)n_clean_unmasked,
                 (unsigned long)total_inj_collateral,
                 (unsigned long)total_mode5_collateral,
                 (unsigned long)total_unexplained_clean_losses,
                 (unsigned long)unmasked_clean_bound_ppm,
                 (total_unexplained_clean_losses == 0) ? "3/N_unmasked" : "Observed_Rate",
                 (unsigned long)total_stale_acks_ignored);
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
                     "# ESP8266_RX_DIAG -> Diag_Reject_Events:%lu (CRC8:%lu, Frame/Stale:%lu, Len:%lu, Sem:%lu)",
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
            UART_MONITOR.println("# NOTE_R24_PARITY -> SerialTransfer uses an equal-reply 1-byte application ACK (PKT_ID_ACK, 5B wire) for parity with BAVA's native 1-byte status ACK (8B wire).");
            UART_MONITOR.println("# NOTE_MODE5 -> SerialTransfer v4.0.0 uses length-prefixed framing without a trailing stop byte; byte (len-1) is CRC-8, so Mode 5 mutates CRC-8 (degenerate with Mode 4) rather than a delimiter.");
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