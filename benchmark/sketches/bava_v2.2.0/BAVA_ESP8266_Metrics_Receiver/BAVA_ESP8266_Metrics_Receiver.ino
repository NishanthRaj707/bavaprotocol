/**
 * @file BAVA_ESP8266_Metrics_Receiver.ino
 * @brief Benchmark Slave for BAVA v2.2.0 Validation Layer (ESP8266 @ 80 MHz)
 *
 * Architecture & Positioning:
 *  - Positioning: Static-memory C99 validation layer and fail-closed commit gate.
 *  - Core: Xtensa LX106 @ 80 MHz (or 160 MHz). Hardware cycle profiling via ESP.getCycleCount().
 *  - Transport: Hardware UART0 @ 921,600 baud (swapped to GPIO 13 / D7 RX and GPIO 15 / D8 TX
 *    when USE_UART0_SWAP == 1, isolating the datalink from the onboard USB-UART bridge).
 *  - Monitoring: Single unified log on ESP32 master — zero secondary serial output on ESP8266;
 *    all RX, sequence, overrun, cycle, and RQ2 metrics are fetched by ESP32 via bava_send_read().
 *  - Strict Harness Rules (F1-F20 Resolved):
 *      * Public API only: reads per-gate counters via bava_get_stats() (zero internal inference).
 *      * ESP.getFreeHeap() baseline captured after UART init, WiFi shutdown, and warm-up.
 *      * Fast 16-entry nibble CRC-32 LUT and zero 64-bit divisions on committed frame path.
 *      * Hardware UART0 RX FIFO overrun detection via Serial.hasOverrun() in SeqStatsPayload.
 *      * Clean current_frame_cycles reset on WAIT_OVERHEAD / WAIT_ZERO / timeout.
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <string.h>
#include "bava.h"

// ---------------------------------------------------------------------------
// Hardware & Pin Configuration
// ---------------------------------------------------------------------------
// 1 = UART0 swapped to D7 (GPIO 13 RX) / D8 (GPIO 15 TX), isolated from USB bridge (Recommended)
// 0 = UART0 default RX (GPIO 3) / TX (GPIO 1)
#define USE_UART0_SWAP      1

#define DatalinkSerial      Serial
#define BAUD_DATALINK       921600
#define SEQ_SYNTAX_DONE     0xFFFFFFFEUL
#define SEQ_END_OF_RUN      0xFFFFFFFFUL

#define VAR_ID_BENCHMARK    0x05
#define VAR_ID_RX_STATS     0x06
#define VAR_ID_RO_0         0x07
#define VAR_ID_RQ2_STATS    0x08
#define VAR_ID_RO_1         0x09
#define VAR_ID_RO_2         0x0A
#define VAR_ID_RO_3         0x0B
#define VAR_ID_SEQ_STATS    0x0C

#ifdef LED_BUILTIN
  #define PIN_STATUS_LED    LED_BUILTIN  // GPIO 2 (D4, active-LOW) on NodeMCU / Wemos D1 Mini
#else
  #define PIN_STATUS_LED    2
#endif

#define PIN_RX_LATENCY_GPIO 5            // GPIO 5 (D1): boot-safe one-way RX latency probe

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

static_assert(sizeof(TestPayload) == 32, "TestPayload must be exactly 32 bytes");
static_assert(sizeof(RxStatsPayload) == 32, "RxStatsPayload must be exactly 32 bytes");
static_assert(sizeof(SeqStatsPayload) == 32, "SeqStatsPayload must be exactly 32 bytes");
static_assert(sizeof(Rq2StatsPayload) == 16, "Rq2StatsPayload must be exactly 16 bytes");

// ---------------------------------------------------------------------------
// Protocol Instance & Buffers
// ---------------------------------------------------------------------------
static bava_handle_t bava;
static TestPayload rx_payload;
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
static uint32_t silent_corruption_count = 0;
static uint32_t duplicate_seq_count = 0;
static uint32_t last_seq_num = 0;
static uint32_t seq_gaps = 0;
static uint32_t seq_missing_frames = 0;
static uint32_t out_of_order_count = 0;
static uint32_t max_seq_seen = 0;
static uint32_t uart_overruns = 0;

static uint16_t rq2_unauthorized_commits = 0;

static uint32_t current_frame_cycles = 0;
static uint32_t max_single_byte_cycles = 0;
static uint32_t min_frame_decode_cycles = 0xFFFFFFFFUL;
static uint32_t max_frame_decode_cycles = 0;
static uint64_t sum_frame_decode_cycles = 0;

static bool led_state = false;
static uint32_t baseline_free_heap = 0;

// 16-entry nibble CRC-32 LUT (64 bytes, zero heap)
static const uint32_t CRC32_NIBBLE_LUT[16] = {
    0x00000000UL, 0x1DB71064UL, 0x3B6E20C8UL, 0x26D930ACUL,
    0x76DC4190UL, 0x6B6B51F4UL, 0x4DB26158UL, 0x5005713CUL,
    0xEDB88320UL, 0xF00F9344UL, 0xD6D6A3E8UL, 0xCB61B38CUL,
    0x9B64C2B0UL, 0x86D3D2D4UL, 0xA00AE278UL, 0xBDBDF21CUL
};

/**
 * @brief Initializes all four read-only guard buffers to their expected patterns.
 */
static void init_ro_guards() {
    memcpy(ro_guard_0, RO_EXPECTED, sizeof(ro_guard_0));
    memcpy(ro_guard_1, RO_EXPECTED, sizeof(ro_guard_1));
    memcpy(ro_guard_2, RO_EXPECTED, sizeof(ro_guard_2));
    memcpy(ro_guard_3, RO_EXPECTED, sizeof(ro_guard_3));
}

/**
 * @brief Verifies whether all four read-only guard buffers remain unmodified.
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
 * @brief Hardware TX callback invoked by BAVA to transmit framed bytes over ESP8266 UART0.
 * @param data Pointer to COBS-encoded frame buffer.
 * @param size Byte count to write.
 */
static void bava_hardware_tx_cb(const uint8_t *data, uint16_t size) {
    if (data != NULL && size > 0) {
        DatalinkSerial.write(data, size);
    }
}

/**
 * @brief Populates tx_stats, tx_seq_stats, and tx_rq2_stats from BAVA's public
 *        bava_get_stats() API and receiver sequence/CPU accumulators.
 */
static void update_tx_stats_structs() {
    bava_gate_stats_t gstats;
    bava_get_stats(&bava, &gstats);

    tx_stats.frames_recv_ok  = frames_received_ok;
    tx_stats.reject_crc      = gstats.gate4_crc;
    tx_stats.reject_framing  = gstats.gate1_frame_bound + gstats.gate2_cobs + gstats.rx_timeouts;
    tx_stats.reject_len      = gstats.gate3_header;
    tx_stats.reject_semantic = gstats.gate5_not_found + gstats.gate5_size + gstats.gate5_ro;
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

    tx_rq2_stats.reject_semantic      = gstats.gate5_not_found + gstats.gate5_size + gstats.gate5_ro;
    tx_rq2_stats.reject_len           = gstats.gate3_header;
    tx_rq2_stats.unauthorized_commits = (uint32_t)rq2_unauthorized_commits + frames_received_ok;
    tx_rq2_stats.ro_buffers_intact    = check_ro_guards_intact() ? 1U : 0U;
    tx_rq2_stats.reserved[0]          = 0U;
    tx_rq2_stats.reserved[1]          = 0U;
    tx_rq2_stats.reserved[2]          = 0U;
}

/**
 * @brief Resets all syntactic, sequence, library gate, and RQ2 counters at run boundaries.
 */
static void reset_benchmark_counters() {
    bava_reset_stats(&bava);
    frames_received_ok = 0;
    silent_corruption_count = 0;
    duplicate_seq_count = 0;
    last_seq_num = 0;
    seq_gaps = 0;
    seq_missing_frames = 0;
    out_of_order_count = 0;
    max_seq_seen = 0;
    uart_overruns = 0;
    rq2_unauthorized_commits = 0;
    min_frame_decode_cycles = 0xFFFFFFFFUL;
    max_frame_decode_cycles = 0;
    sum_frame_decode_cycles = 0;
    max_single_byte_cycles = 0;
    current_frame_cycles = 0;
    init_ro_guards();
}

/**
 * @brief Arduino setup routine: disables WiFi RF jitter, initializes UART0 @ 921,600 baud
 *        (optionally swapped to D7/D8), and registers all BAVA benchmark/RQ2 variables.
 */
void setup() {
    pinMode(PIN_STATUS_LED, OUTPUT);
    digitalWrite(PIN_STATUS_LED, LOW);   // Active-LOW onboard LED ON during setup
    pinMode(PIN_RX_LATENCY_GPIO, OUTPUT);
    digitalWrite(PIN_RX_LATENCY_GPIO, LOW);

    // Disable WiFi radio so RF/beacon ISRs do not disturb 921,600 baud timing
    WiFi.persistent(false);
    WiFi.mode(WIFI_OFF);
    WiFi.forceSleepBegin();
    delay(1);

    init_ro_guards();

    DatalinkSerial.setRxBufferSize(1024);
    DatalinkSerial.begin(BAUD_DATALINK);
    #if USE_UART0_SWAP
      DatalinkSerial.swap();             // GPIO 13 (D7) RX / GPIO 15 (D8) TX
    #endif
    while (DatalinkSerial.available()) {
        (void)DatalinkSerial.read();
    }

    bava_init(&bava, bava_hardware_tx_cb);

    bava_register_var(&bava, VAR_ID_BENCHMARK, &rx_payload, sizeof(TestPayload), BAVA_PERM_READ_WRITE);
    bava_register_var(&bava, VAR_ID_RX_STATS,  &tx_stats, sizeof(RxStatsPayload), BAVA_PERM_READ_WRITE);
    bava_register_var(&bava, VAR_ID_SEQ_STATS, &tx_seq_stats, sizeof(SeqStatsPayload), BAVA_PERM_READ_WRITE);
    bava_register_var(&bava, VAR_ID_RQ2_STATS, &tx_rq2_stats, sizeof(Rq2StatsPayload), BAVA_PERM_READ_WRITE);
    bava_register_var(&bava, VAR_ID_RO_0, ro_guard_0, sizeof(ro_guard_0), BAVA_PERM_READ_ONLY);
    bava_register_var(&bava, VAR_ID_RO_1, ro_guard_1, sizeof(ro_guard_1), BAVA_PERM_READ_ONLY);
    bava_register_var(&bava, VAR_ID_RO_2, ro_guard_2, sizeof(ro_guard_2), BAVA_PERM_READ_ONLY);
    bava_register_var(&bava, VAR_ID_RO_3, ro_guard_3, sizeof(ro_guard_3), BAVA_PERM_READ_ONLY);

    delay(100);
    digitalWrite(PIN_STATUS_LED, HIGH);  // Active-LOW onboard LED OFF once ready
}

/**
 * @brief Main Arduino receiver loop: profiles byte parsing via ESP.getCycleCount(),
 *        detects UART0 overruns, tracks sequence continuity, and exposes all telemetry
 *        structs in RAM for unified reporting via ESP32 bava_send_read().
 */
void loop() {
    if (DatalinkSerial.hasOverrun()) {
        uart_overruns++;
    }

    while (DatalinkSerial.available()) {
        uint8_t b = (uint8_t)DatalinkSerial.read();
        if (!warmup_passed && frames_received_ok == 0) {
            static uint8_t pre_warmup_rx_cnt = 0;
            if ((++pre_warmup_rx_cnt & 0x1FU) == 0U) {
                led_state = !led_state;
                digitalWrite(PIN_STATUS_LED, led_state ? LOW : HIGH);
            }
        }
        if (bava.rx_state == BAVA_STATE_WAIT_OVERHEAD && b != 0x00) {
            digitalWrite(PIN_RX_LATENCY_GPIO, HIGH);
        }

        // ==================== [TIMED_SECTION_START: RTT & CYCLE PROFILING] ====================
        uint32_t c_start = ESP.getCycleCount();
        bava_process_byte(&bava, b);
        uint32_t byte_cycles = ESP.getCycleCount() - c_start;
        // ==================== [TIMED_SECTION_END] ====================

        if (bava.rx_state == BAVA_STATE_WAIT_ZERO) {
            current_frame_cycles = 0;
            digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
        } else {
            current_frame_cycles += byte_cycles;
            if (byte_cycles > max_single_byte_cycles) {
                max_single_byte_cycles = byte_cycles;
            }
            if (b == 0x00 && !bava_var_updated(&bava, VAR_ID_BENCHMARK)) {
                // Frame ended without committing VAR_ID_BENCHMARK (rejected or non-benchmark): clear cycles
                current_frame_cycles = 0;
                digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
            }
        }
    }

    bava_tick(&bava, millis());
    bava_poll(&bava);

    // Clear stale cycles if bava_tick() expired an incomplete RX frame
    if (bava.rx_state == BAVA_STATE_WAIT_OVERHEAD && !bava_var_updated(&bava, VAR_ID_BENCHMARK)) {
        current_frame_cycles = 0;
        digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
    }

    static const uint8_t RO_IDS[4] = {VAR_ID_RO_0, VAR_ID_RO_1, VAR_ID_RO_2, VAR_ID_RO_3};
    for (uint8_t r = 0; r < 4; r++) {
        if (bava_var_updated(&bava, RO_IDS[r])) {
            bava_var_clear_update_status(&bava, RO_IDS[r]);
            rq2_unauthorized_commits++;
        }
    }

    if (bava_var_updated(&bava, VAR_ID_BENCHMARK)) {
        TestPayload snapshot;

        uint32_t c_start = ESP.getCycleCount();
        bool read_ok = bava_read_var(&bava, VAR_ID_BENCHMARK, &snapshot, sizeof(snapshot));
        uint32_t read_cycles = ESP.getCycleCount() - c_start;

        if (read_ok) {
            bava_var_clear_update_status(&bava, VAR_ID_BENCHMARK);

            uint32_t total_decode_cycles = current_frame_cycles + read_cycles;
            current_frame_cycles = 0;
            digitalWrite(PIN_RX_LATENCY_GPIO, LOW);

            // Warm-Up frames (seq_num == 0): reset cleanly per RUN_ID and capture free heap baseline
            if (snapshot.seq_num == 0) {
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
                return;
            }

            // End of 100,000-frame Syntactic Run -> freeze stats in RAM for ESP32 bava_send_read()
            if (snapshot.seq_num == SEQ_SYNTAX_DONE) {
                update_tx_stats_structs();
                rq2_phase_active = true;
                bava_reset_stats(&bava);
                frames_received_ok = 0;
                rq2_unauthorized_commits = 0;
                init_ro_guards();
                return;
            }

            // End of RQ2 Campaign -> populate tx_rq2_stats in RAM for ESP32 bava_send_read()
            if (snapshot.seq_num == SEQ_END_OF_RUN) {
                update_tx_stats_structs();
                rq2_phase_active = false;
                return;
            }

            // Normal Syntactic Frame Processing (or unexpected commit during RQ2)
            frames_received_ok++;
            if (!rq2_phase_active) {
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
            }
        }
    }
}

