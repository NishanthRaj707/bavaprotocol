/**
 * @file COBS_CRC16_ESP8266_Metrics_Receiver.ino
 * @brief Benchmark Slave for Plain COBS + CRC-16-CCITT Control Baseline (ESP8266 @ 80 MHz)
 *
 * Architecture & Positioning:
 *  - Positioning: Standalone static-memory Plain COBS + CRC-16-CCITT framing-only baseline
 *    (zero heap allocation, no variable dictionary, no Gate 5 semantic validation) with a
 *    1-byte sequence-tagged application ACK (Rule R24 equal-reply parity with BAVA_WRITE_ACK).
 *  - Core: Xtensa LX106 @ 80 MHz. Hardware cycle profiling via ESP.getCycleCount().
 *  - Transport: Hardware UART0 @ 921,600 baud (swapped to GPIO 13 / D7 RX and GPIO 15 / D8 TX
 *    when USE_UART0_SWAP == 1, isolating the datalink from the onboard USB-UART bridge).
 *  - Monitoring: Single unified log on ESP32 master — zero secondary serial output on ESP8266;
 *    all RX, sequence, overrun, cycle, and RQ2 metrics are fetched by ESP32 via PKT_ID_REQ_STATS.
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Hardware & Pin Configuration
// ---------------------------------------------------------------------------
#define USE_UART0_SWAP      1

#define DatalinkSerial      Serial
#define BAUD_DATALINK       921600
#define RX_TIMEOUT_MS       100UL
#define SEQ_SYNTAX_DONE     0xFFFFFFFEUL
#define SEQ_END_OF_RUN      0xFFFFFFFFUL

#define PKT_ID_ACK          0x04
#define PKT_ID_BENCHMARK    0x05
#define PKT_ID_RX_STATS     0x06
#define PKT_ID_RO_0         0x07
#define PKT_ID_RQ2_STATS    0x08
#define PKT_ID_RO_1         0x09
#define PKT_ID_RO_2         0x0A
#define PKT_ID_RO_3         0x0B
#define PKT_ID_SEQ_STATS    0x0C
#define PKT_ID_REQ_STATS    0x0D

#define MAX_FRAME_PAYLOAD   64U
#define MAX_RAW_FRAME       (MAX_FRAME_PAYLOAD + 4U)
#define COBS_MAX_DECODED_LEN MAX_RAW_FRAME
#define COBS_TX_BUF_SIZE    (MAX_RAW_FRAME + 8U)

#ifdef LED_BUILTIN
  #define PIN_STATUS_LED    LED_BUILTIN  // GPIO 2 (D4, active-LOW)
#else
  #define PIN_STATUS_LED    2
#endif

#define PIN_RX_LATENCY_GPIO 5            // GPIO 5 (D1): boot-safe one-way RX latency probe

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
    uint32_t lib_accepted_unfiltered;
    uint8_t  ro_buffers_intact;
    uint8_t  reserved[3];
};

static_assert(sizeof(TestPayload) == 32, "TestPayload must be exactly 32 bytes");
static_assert(sizeof(RxStatsPayload) == 32, "RxStatsPayload must be exactly 32 bytes");
static_assert(sizeof(SeqStatsPayload) == 32, "SeqStatsPayload must be exactly 32 bytes");
static_assert(sizeof(Rq2StatsPayload) == 16, "Rq2StatsPayload must be exactly 16 bytes");

// ---------------------------------------------------------------------------
// Minimal Static-Memory Plain COBS + CRC-16-CCITT Framing Module
// ---------------------------------------------------------------------------
enum cobs_parser_state_t : uint8_t {
    COBS_STATE_WAIT_CODE = 0,
    COBS_STATE_READ_DATA = 1,
    COBS_STATE_WAIT_ZERO = 2
};

enum cobs_rx_result_t : uint8_t {
    COBS_RX_NONE        = 0,
    COBS_RX_FRAME_OK    = 1,
    COBS_RX_ERR_FRAMING = 2,
    COBS_RX_ERR_LEN     = 3,
    COBS_RX_ERR_CRC     = 4
};

struct cobs_crc16_handle_t {
    uint8_t  tx_raw[MAX_RAW_FRAME];
    uint8_t  tx_buf[COBS_TX_BUF_SIZE];
    uint8_t  rx_buf[MAX_RAW_FRAME];
    uint16_t rx_len;
    uint8_t  state;
    uint8_t  code;
    uint8_t  block_rem;
    uint8_t  rx_id;
    uint8_t  rx_payload_len;
    uint32_t rx_last_byte_ms;
    uint32_t reject_framing;
    uint32_t reject_len;
    uint32_t reject_crc;
    uint32_t rx_timeouts;
};

// ---------------------------------------------------------------------------
// Instance & Static Buffers
// ---------------------------------------------------------------------------
static cobs_crc16_handle_t cobs_h;
static RxStatsPayload tx_stats;
static SeqStatsPayload tx_seq_stats;
static Rq2StatsPayload tx_rq2_stats;

static const uint8_t RO_EXPECTED[16] = {
    0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE, 0xBA, 0xBE,
    0xA5, 0x5A, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC
};
static uint8_t ro_guard_0[1];
static uint8_t ro_guard_1[4];
static uint8_t ro_guard_2[8];
static uint8_t ro_guard_3[16];

static uint32_t active_run_id = 0;
static bool     warmup_passed = false;
static bool     rq2_phase_active = false;

static uint32_t frames_received_ok = 0;
static uint32_t reject_semantic = 0;
static uint32_t silent_corruption_count = 0;
static uint32_t duplicate_seq_count = 0;
static uint32_t last_seq_num = 0;
static uint32_t seq_gaps = 0;
static uint32_t seq_missing_frames = 0;
static uint32_t out_of_order_count = 0;
static uint32_t max_seq_seen = 0;
static uint32_t uart_overruns = 0;

static uint32_t rq2_lib_accepted_unfiltered = 0;

static uint32_t current_frame_cycles = 0;
static uint32_t max_single_byte_cycles = 0;
static uint32_t min_frame_decode_cycles = 0xFFFFFFFFUL;
static uint32_t max_frame_decode_cycles = 0;
static uint64_t sum_frame_decode_cycles = 0;

static bool led_state = false;
static uint32_t baseline_free_heap = 0;

// 16-entry nibble CRC-32 LUT (IEEE 802.3 0xEDB88320, zero heap)
static const uint32_t CRC32_NIBBLE_LUT[16] = {
    0x00000000UL, 0x1DB71064UL, 0x3B6E20C8UL, 0x26D930ACUL,
    0x76DC4190UL, 0x6B6B51F4UL, 0x4DB26158UL, 0x5005713CUL,
    0xEDB88320UL, 0xF00F9344UL, 0xD6D6A3E8UL, 0xCB61B38CUL,
    0x9B64C2B0UL, 0x86D3D2D4UL, 0xA00AE278UL, 0xBDBDF21CUL
};

// 16-entry nibble CRC-16-CCITT LUT (poly 0x1021, MSB-first)
static const uint16_t CRC16_CCITT_NIBBLE_LUT[16] = {
    0x0000U, 0x1021U, 0x2042U, 0x3063U,
    0x4084U, 0x50A5U, 0x60C6U, 0x70E7U,
    0x8108U, 0x9129U, 0xA14AU, 0xB16BU,
    0xC18CU, 0xD1ADU, 0xE1CEU, 0xF1EFU
};

/**
 * @brief Initializes all four read-only guard buffers to their expected reference patterns.
 */
static void init_ro_guards() {
    memcpy(ro_guard_0, RO_EXPECTED, sizeof(ro_guard_0));
    memcpy(ro_guard_1, RO_EXPECTED, sizeof(ro_guard_1));
    memcpy(ro_guard_2, RO_EXPECTED, sizeof(ro_guard_2));
    memcpy(ro_guard_3, RO_EXPECTED, sizeof(ro_guard_3));
}

/**
 * @brief Verifies whether all four read-only guard buffers remain completely unmodified.
 * @return True if every byte across ro_guard_0..3 matches RO_EXPECTED.
 */
static bool check_ro_guards_intact() {
    return (memcmp(ro_guard_0, RO_EXPECTED, sizeof(ro_guard_0)) == 0) &&
           (memcmp(ro_guard_1, RO_EXPECTED, sizeof(ro_guard_1)) == 0) &&
           (memcmp(ro_guard_2, RO_EXPECTED, sizeof(ro_guard_2)) == 0) &&
           (memcmp(ro_guard_3, RO_EXPECTED, sizeof(ro_guard_3)) == 0);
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
 * @brief Computes CRC-16-CCITT (poly 0x1021, init 0xFFFF) via 16-entry nibble LUT.
 * @param data Pointer to input byte buffer.
 * @param len  Number of bytes to hash.
 * @return 16-bit CRC-16-CCITT checksum.
 */
static uint16_t compute_crc16_ccitt(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFFU;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        crc = (uint16_t)((crc << 4U) ^ CRC16_CCITT_NIBBLE_LUT[((crc >> 12U) ^ (b >> 4U)) & 0x0FU]);
        crc = (uint16_t)((crc << 4U) ^ CRC16_CCITT_NIBBLE_LUT[((crc >> 12U) ^ (b & 0x0FU)) & 0x0FU]);
    }
    return crc;
}

/**
 * @brief Initializes the static-memory Plain COBS + CRC-16 framing handle.
 * @param h Pointer to cobs_crc16_handle_t instance.
 */
static void cobs_init(cobs_crc16_handle_t *h) {
    memset(h, 0, sizeof(*h));
    h->state = COBS_STATE_WAIT_CODE;
}

/**
 * @brief Resets the RX parser state machine to COBS_STATE_WAIT_CODE without clearing cumulative stats.
 * @param h Pointer to cobs_crc16_handle_t instance.
 */
static void cobs_reset_rx(cobs_crc16_handle_t *h) {
    h->rx_len = 0U;
    h->state = COBS_STATE_WAIT_CODE;
    h->code = 0U;
    h->block_rem = 0U;
    h->rx_id = 0U;
    h->rx_payload_len = 0U;
}

/**
 * @brief Checks RX inactivity timer and resets parser state if RX_TIMEOUT_MS elapsed mid-frame.
 * @param h      Pointer to cobs_crc16_handle_t instance.
 * @param now_ms Current timestamp in milliseconds.
 * @return True if an incomplete frame timed out and was discarded.
 */
static bool cobs_tick(cobs_crc16_handle_t *h, uint32_t now_ms) {
    if (h->state != COBS_STATE_WAIT_CODE) {
        if ((uint32_t)(now_ms - h->rx_last_byte_ms) >= RX_TIMEOUT_MS) {
            cobs_reset_rx(h);
            h->rx_timeouts++;
            h->reject_framing++;
            return true;
        }
    }
    return false;
}

/**
 * @brief Encodes a raw byte buffer using canonical COBS with a trailing 0x00 delimiter.
 * @param src     Pointer to raw input bytes.
 * @param src_len Number of raw input bytes.
 * @param dst     Destination wire buffer (capacity >= src_len + 2 + src_len/254).
 * @return Total encoded wire length including trailing 0x00 delimiter.
 */
static uint16_t cobs_encode(const uint8_t *src, uint16_t src_len, uint8_t *dst) {
    uint16_t read_idx = 0U;
    uint16_t write_idx = 1U;
    uint16_t code_idx = 0U;
    uint8_t  code = 1U;

    while (read_idx < src_len) {
        if (src[read_idx] == 0x00U) {
            dst[code_idx] = code;
            code_idx = write_idx++;
            code = 1U;
        } else {
            dst[write_idx++] = src[read_idx];
            code++;
            if (code == 0xFFU) {
                dst[code_idx] = code;
                code_idx = write_idx++;
                code = 1U;
            }
        }
        read_idx++;
    }
    dst[code_idx] = code;
    dst[write_idx++] = 0x00U;
    return write_idx;
}

/**
 * @brief Incrementally decodes one incoming UART byte via the canonical 3-state COBS + CRC-16 parser.
 * @param h      Pointer to cobs_crc16_handle_t instance.
 * @param b      Incoming UART byte.
 * @param now_ms Current timestamp in milliseconds.
 * @return Parse status (COBS_RX_NONE, COBS_RX_FRAME_OK, or framing/length/CRC error).
 */
static cobs_rx_result_t cobs_process_byte(cobs_crc16_handle_t *h, uint8_t b, uint32_t now_ms) {
    h->rx_last_byte_ms = now_ms;

    if (h->state == COBS_STATE_WAIT_CODE) {
        if (b == 0x00U) {
            return COBS_RX_NONE;
        }
        h->code = b;
        h->block_rem = (uint8_t)(b - 1U);
        h->rx_len = 0U;
        h->state = COBS_STATE_READ_DATA;
        return COBS_RX_NONE;
    }

    if (h->state == COBS_STATE_READ_DATA) {
        if (b == 0x00U) {
            h->state = COBS_STATE_WAIT_CODE;
            if (h->block_rem != 0U) {
                h->rx_len = 0U;
                h->reject_framing++;
                return COBS_RX_ERR_FRAMING;
            }

            uint16_t raw_len = h->rx_len;
            if (raw_len < 4U) {
                h->reject_len++;
                return COBS_RX_ERR_LEN;
            }

            uint8_t declared_len = h->rx_buf[1];
            if ((uint16_t)declared_len != (uint16_t)(raw_len - 4U) || declared_len > MAX_FRAME_PAYLOAD) {
                h->reject_len++;
                return COBS_RX_ERR_LEN;
            }

            uint16_t calc_crc = compute_crc16_ccitt(h->rx_buf, (size_t)(2U + declared_len));
            uint16_t wire_crc = (uint16_t)h->rx_buf[2U + declared_len] |
                                ((uint16_t)h->rx_buf[3U + declared_len] << 8U);
            if (calc_crc != wire_crc) {
                h->reject_crc++;
                return COBS_RX_ERR_CRC;
            }

            h->rx_id = h->rx_buf[0];
            h->rx_payload_len = declared_len;
            return COBS_RX_FRAME_OK;
        }

        if (h->block_rem > 0U) {
            if (h->rx_len >= COBS_MAX_DECODED_LEN) {
                h->reject_len++;
                h->state = COBS_STATE_WAIT_ZERO;
                return COBS_RX_ERR_LEN;
            }
            h->rx_buf[h->rx_len++] = b;
            h->block_rem--;
        } else {
            if (h->code < 0xFFU) {
                if (h->rx_len >= COBS_MAX_DECODED_LEN) {
                    h->reject_len++;
                    h->state = COBS_STATE_WAIT_ZERO;
                    return COBS_RX_ERR_LEN;
                }
                h->rx_buf[h->rx_len++] = 0x00U;
            }
            h->code = b;
            h->block_rem = (uint8_t)(b - 1U);
        }
        return COBS_RX_NONE;
    }

    // COBS_STATE_WAIT_ZERO (overflow resync)
    if (b == 0x00U) {
        h->state = COBS_STATE_WAIT_CODE;
        h->rx_len = 0U;
    }
    return COBS_RX_NONE;
}

/**
 * @brief Encodes [ID][LEN][PAYLOAD][CRC16_LO][CRC16_HI] with COBS + 0x00 delimiter and writes to DatalinkSerial.
 * @param h       Pointer to cobs_crc16_handle_t instance.
 * @param pkt_id  Packet identifier byte.
 * @param payload Pointer to payload bytes.
 * @param len     Payload length in bytes (0..MAX_FRAME_PAYLOAD).
 */
static void send_framed_packet(cobs_crc16_handle_t *h, uint8_t pkt_id, const void *payload, uint8_t len) {
    if (len > MAX_FRAME_PAYLOAD) {
        return;
    }

    h->tx_raw[0] = pkt_id;
    h->tx_raw[1] = len;
    if (len > 0U && payload != NULL) {
        memcpy(h->tx_raw + 2U, payload, len);
    }

    uint16_t raw_crc_len = (uint16_t)(2U + len);
    uint16_t crc = compute_crc16_ccitt(h->tx_raw, raw_crc_len);
    h->tx_raw[raw_crc_len]      = (uint8_t)(crc & 0xFFU);
    h->tx_raw[raw_crc_len + 1U] = (uint8_t)((crc >> 8U) & 0xFFU);
    uint16_t raw_len = (uint16_t)(raw_crc_len + 2U);

    uint16_t wire_len = cobs_encode(h->tx_raw, raw_len, h->tx_buf);
    DatalinkSerial.write(h->tx_buf, wire_len);
}

/**
 * @brief Sends a 1-byte application ACK (PKT_ID_ACK, 7B wire) for Rule R24 parity with BAVA.
 * @param ack_tag 1-byte ACK tag (seq_num & 0xFF for benchmark/warmup, 0x00 for markers/RQ2).
 */
static void send_ack_packet(uint8_t ack_tag) {
    send_framed_packet(&cobs_h, PKT_ID_ACK, &ack_tag, 1U);
}

/**
 * @brief Populates tx_stats, tx_seq_stats, and tx_rq2_stats snapshots for remote ESP32 query.
 */
static void update_tx_stats_structs() {
    tx_stats.frames_recv_ok  = frames_received_ok;
    tx_stats.reject_crc      = cobs_h.reject_crc;
    tx_stats.reject_framing  = cobs_h.reject_framing;
    tx_stats.reject_len      = cobs_h.reject_len;
    tx_stats.reject_semantic = reject_semantic;
    tx_stats.silent_corrupt  = silent_corruption_count;
    tx_stats.duplicates      = duplicate_seq_count;
    tx_stats.min_decode_cyc  = (min_frame_decode_cycles == 0xFFFFFFFFUL) ? 0UL : min_frame_decode_cycles;

    tx_seq_stats.seq_gaps           = seq_gaps;
    tx_seq_stats.seq_missing_frames = seq_missing_frames;
    tx_seq_stats.out_of_order_count = out_of_order_count;
    tx_seq_stats.max_seq_seen       = max_seq_seen;
    tx_seq_stats.uart_overruns      = uart_overruns;
    tx_seq_stats.max_byte_cyc       = max_single_byte_cycles;
    tx_seq_stats.avg_decode_cyc     = (frames_received_ok > 0) ? (uint32_t)(sum_frame_decode_cycles / frames_received_ok) : 0UL;
    tx_seq_stats.max_decode_cyc     = max_frame_decode_cycles;

    tx_rq2_stats.reject_semantic         = 0UL;
    tx_rq2_stats.reject_len              = 0UL;
    tx_rq2_stats.lib_accepted_unfiltered = rq2_lib_accepted_unfiltered;
    tx_rq2_stats.ro_buffers_intact       = check_ro_guards_intact() ? 1U : 0U;
    tx_rq2_stats.reserved[0]             = 0U;
    tx_rq2_stats.reserved[1]             = 0U;
    tx_rq2_stats.reserved[2]             = 0U;
}

/**
 * @brief Resets all syntactic, framing, sequence, and RQ2 counters at run boundaries.
 */
static void reset_benchmark_counters() {
    frames_received_ok = 0;
    cobs_h.reject_crc = 0;
    cobs_h.reject_framing = 0;
    cobs_h.reject_len = 0;
    cobs_h.rx_timeouts = 0;
    reject_semantic = 0;
    silent_corruption_count = 0;
    duplicate_seq_count = 0;
    last_seq_num = 0;
    seq_gaps = 0;
    seq_missing_frames = 0;
    out_of_order_count = 0;
    max_seq_seen = 0;
    uart_overruns = 0;
    rq2_lib_accepted_unfiltered = 0;
    min_frame_decode_cycles = 0xFFFFFFFFUL;
    max_frame_decode_cycles = 0;
    sum_frame_decode_cycles = 0;
    max_single_byte_cycles = 0;
    current_frame_cycles = 0;
    init_ro_guards();
}

/**
 * @brief Arduino setup routine: disables WiFi RF jitter, initializes UART0 @ 921,600 baud
 *        (swapped to D7/D8), and initializes the static COBS + CRC-16 framing handle.
 */
void setup() {
    pinMode(PIN_STATUS_LED, OUTPUT);
    digitalWrite(PIN_STATUS_LED, LOW);
    pinMode(PIN_RX_LATENCY_GPIO, OUTPUT);
    digitalWrite(PIN_RX_LATENCY_GPIO, LOW);

    WiFi.persistent(false);
    WiFi.mode(WIFI_OFF);
    WiFi.forceSleepBegin();
    delay(1);

    init_ro_guards();
    cobs_init(&cobs_h);

    DatalinkSerial.setRxBufferSize(1024);
    DatalinkSerial.begin(BAUD_DATALINK);
    #if USE_UART0_SWAP
      DatalinkSerial.swap();             // GPIO 13 (D7) RX / GPIO 15 (D8) TX
    #endif
    while (DatalinkSerial.available()) {
        (void)DatalinkSerial.read();
    }

    delay(100);
    digitalWrite(PIN_STATUS_LED, HIGH);
}

/**
 * @brief Main Arduino receiver loop: profiles COBS + CRC-16 parsing via ESP.getCycleCount(),
 *        synthesizes Rule R24 sequence-tagged ACKs, tracks sequence continuity, and serves stats.
 */
void loop() {
    if (DatalinkSerial.hasOverrun()) {
        uart_overruns++;
    }

    uint32_t now_ms = millis();

    while (DatalinkSerial.available()) {
        uint8_t b = (uint8_t)DatalinkSerial.read();

        if (!warmup_passed && frames_received_ok == 0) {
            static uint8_t pre_warmup_rx_cnt = 0;
            if ((++pre_warmup_rx_cnt & 0x1FU) == 0U) {
                led_state = !led_state;
                digitalWrite(PIN_STATUS_LED, led_state ? LOW : HIGH);
            }
        }

        if (cobs_h.state == COBS_STATE_WAIT_CODE && b != 0x00U) {
            digitalWrite(PIN_RX_LATENCY_GPIO, HIGH);
        }

        // ==================== [TIMED_SECTION_START: RTT & CYCLE PROFILING] ====================
        uint32_t c_start = ESP.getCycleCount();
        cobs_rx_result_t res = cobs_process_byte(&cobs_h, b, now_ms);
        uint32_t byte_cycles = ESP.getCycleCount() - c_start;
        // ==================== [TIMED_SECTION_END] ====================

        current_frame_cycles += byte_cycles;
        if (byte_cycles > max_single_byte_cycles) {
            max_single_byte_cycles = byte_cycles;
        }

        if (res == COBS_RX_FRAME_OK) {
            uint8_t pkt_id = cobs_h.rx_id;
            uint8_t p_len  = cobs_h.rx_payload_len;

            // Remote Stats Read Handler (ESP32 queries 0x06, 0x0C, 0x08 via PKT_ID_REQ_STATS)
            if (pkt_id == PKT_ID_REQ_STATS && p_len == 1U) {
                uint8_t req_id = cobs_h.rx_buf[2];
                current_frame_cycles = 0;
                digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                update_tx_stats_structs();
                if (req_id == PKT_ID_RX_STATS) {
                    send_framed_packet(&cobs_h, PKT_ID_RX_STATS, &tx_stats, sizeof(RxStatsPayload));
                } else if (req_id == PKT_ID_SEQ_STATS) {
                    send_framed_packet(&cobs_h, PKT_ID_SEQ_STATS, &tx_seq_stats, sizeof(SeqStatsPayload));
                } else if (req_id == PKT_ID_RQ2_STATS) {
                    send_framed_packet(&cobs_h, PKT_ID_RQ2_STATS, &tx_rq2_stats, sizeof(Rq2StatsPayload));
                }
                continue;
            }

            if (rq2_phase_active) {
                if (pkt_id == PKT_ID_BENCHMARK && p_len == sizeof(TestPayload)) {
                    TestPayload marker;
                    memcpy(&marker, cobs_h.rx_buf + 2U, sizeof(TestPayload));
                    if (marker.seq_num == SEQ_END_OF_RUN) {
                        current_frame_cycles = 0;
                        digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                        send_ack_packet(0x00U);
                        update_tx_stats_structs();
                        rq2_phase_active = false;
                        continue;
                    }
                }
                // Record packets accepted by Plain COBS + CRC-16 framing without semantic filtering
                rq2_lib_accepted_unfiltered++;
                current_frame_cycles = 0;
                digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                send_ack_packet(0x00U);
                continue;
            }

            if (pkt_id == PKT_ID_BENCHMARK) {
                if (p_len != sizeof(TestPayload)) {
                    cobs_h.reject_len++;
                    current_frame_cycles = 0;
                    digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                    continue;
                }

                TestPayload snapshot;
                // ==================== [TIMED_SECTION_START: RTT & CYCLE PROFILING] ====================
                uint32_t c_read = ESP.getCycleCount();
                memcpy(&snapshot, cobs_h.rx_buf + 2U, sizeof(TestPayload));
                uint32_t read_cycles = ESP.getCycleCount() - c_read;
                // ==================== [TIMED_SECTION_END] ====================

                uint32_t total_decode_cycles = current_frame_cycles + read_cycles;
                current_frame_cycles = 0;

                // Warm-Up frames (seq_num == 0): reset per RUN_ID and capture free heap baseline
                if (snapshot.seq_num == 0) {
                    uint8_t ack_tag = (uint8_t)(snapshot.seq_num & 0xFFU);
                    send_ack_packet(ack_tag);
                    digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                    uint32_t rx_run_id = (uint32_t)snapshot.telemetry[0];
                    if (!warmup_passed || rx_run_id != active_run_id) {
                        active_run_id = rx_run_id;
                        rq2_phase_active = false;
                        reset_benchmark_counters();
                        baseline_free_heap = ESP.getFreeHeap();
                        update_tx_stats_structs();
                        warmup_passed = true;
                    }
                    led_state = !led_state;
                    digitalWrite(PIN_STATUS_LED, led_state ? LOW : HIGH);
                    continue;
                }

                // End of 100,000-frame Syntactic Run -> freeze stats and enter RQ2 phase
                if (snapshot.seq_num == SEQ_SYNTAX_DONE) {
                    update_tx_stats_structs();
                    send_ack_packet(0x00U);
                    digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                    rq2_phase_active = true;
                    rq2_lib_accepted_unfiltered = 0;
                    init_ro_guards();
                    continue;
                }

                // End of RQ2 fallback marker
                if (snapshot.seq_num == SEQ_END_OF_RUN) {
                    update_tx_stats_structs();
                    send_ack_packet(0x00U);
                    digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                    continue;
                }

                // Rule R24 equal-reply 1-byte sequence-tagged ACK
                uint8_t ack_tag = (uint8_t)(snapshot.seq_num & 0xFFU);
                send_ack_packet(ack_tag);
                digitalWrite(PIN_RX_LATENCY_GPIO, LOW);

                frames_received_ok++;
                sum_frame_decode_cycles += total_decode_cycles;
                if (total_decode_cycles < min_frame_decode_cycles) min_frame_decode_cycles = total_decode_cycles;
                if (total_decode_cycles > max_frame_decode_cycles) max_frame_decode_cycles = total_decode_cycles;

                uint32_t expected_crc = compute_app_crc32((const uint8_t*)&snapshot, 28);
                if (expected_crc != snapshot.app_crc32) {
                    silent_corruption_count++;
                }

                uint32_t s = snapshot.seq_num;
                if (s > max_seq_seen) {
                    max_seq_seen = s;
                }
                if (s == last_seq_num && frames_received_ok > 1) {
                    duplicate_seq_count++;
                } else if (s < last_seq_num) {
                    out_of_order_count++;
                } else if (s > last_seq_num + 1UL) {
                    seq_gaps++;
                    seq_missing_frames += (s - last_seq_num - 1UL);
                    last_seq_num = s;
                } else {
                    last_seq_num = s;
                }

                if (frames_received_ok % 1000 == 0) {
                    led_state = !led_state;
                    digitalWrite(PIN_STATUS_LED, led_state ? LOW : HIGH);
                }
            } else {
                reject_semantic++;
                current_frame_cycles = 0;
                digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
            }
        } else if (res != COBS_RX_NONE) {
            current_frame_cycles = 0;
            digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
        }
    }

    if (cobs_tick(&cobs_h, now_ms)) {
        current_frame_cycles = 0;
        digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
    }
}

