/**
 * @file SerialTransfer_ESP8266_Metrics_Receiver.ino
 * @brief Benchmark Slave for SerialTransfer v4.0.0 Control Baseline (ESP8266 @ 80 MHz)
 *
 * Architecture & Positioning:
 *  - Positioning: PowerBroker2's SerialTransfer (unmodified) serves as the comparative
 *    framing-only baseline (START 0x7E | ID | LEN | PAYLOAD | CRC-8) with a synthesized
 *    1-byte application status ACK (Rule R24 equal-reply parity with BAVA_WRITE_ACK).
 *  - Core: Xtensa LX106 @ 80 MHz. Hardware cycle profiling via ESP.getCycleCount().
 *  - Transport: Hardware UART0 @ 921,600 baud (swapped to GPIO 13 / D7 RX and GPIO 15 / D8 TX
 *    when USE_UART0_SWAP == 1, isolating the datalink from the onboard USB-UART bridge).
 *  - Monitoring: Single unified log on ESP32 master — zero secondary serial output on ESP8266;
 *    all RX, sequence, overrun, cycle, and RQ2 metrics are fetched by ESP32 via PKT_ID_REQ_STATS.
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <SerialTransfer.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Hardware & Pin Configuration
// ---------------------------------------------------------------------------
#define USE_UART0_SWAP      1

#define DatalinkSerial      Serial
#define BAUD_DATALINK       921600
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
    uint32_t unauthorized_commits;
    uint8_t  ro_buffers_intact;
    uint8_t  reserved[3];
};

static_assert(sizeof(TestPayload) == 32, "TestPayload must be exactly 32 bytes");
static_assert(sizeof(RxStatsPayload) == 32, "RxStatsPayload must be exactly 32 bytes");
static_assert(sizeof(SeqStatsPayload) == 32, "SeqStatsPayload must be exactly 32 bytes");
static_assert(sizeof(Rq2StatsPayload) == 16, "Rq2StatsPayload must be exactly 16 bytes");

// ---------------------------------------------------------------------------
// Instance & Buffers
// ---------------------------------------------------------------------------
static SerialTransfer transfer;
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
static uint32_t reject_crc = 0;
static uint32_t reject_framing = 0;
static uint32_t reject_len = 0;
static uint32_t reject_semantic = 0;
static uint32_t silent_corruption_count = 0;
static uint32_t duplicate_seq_count = 0;
static uint32_t last_seq_num = 0;
static uint32_t seq_gaps = 0;
static uint32_t seq_missing_frames = 0;
static uint32_t out_of_order_count = 0;
static uint32_t max_seq_seen = 0;
static uint32_t uart_overruns = 0;

static uint32_t rq2_lib_accepted_semantic = 0;
static uint32_t rq2_lib_accepted_oversize = 0;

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
 * @brief Sends a 1-byte application ACK (PKT_ID_ACK) for Rule R24 parity with BAVA.
 * @param ack_tag 1-byte ACK tag (seq_num & 0xFF for benchmark/warmup, 0x00 for markers/RQ2).
 */
static void send_ack_packet(uint8_t ack_tag) {
    transfer.txObj(ack_tag, 0);
    transfer.sendData(1U, PKT_ID_ACK);
}

/**
 * @brief Populates tx_stats, tx_seq_stats, and tx_rq2_stats for remote ESP32 query.
 */
static void update_tx_stats_structs() {
    tx_stats.frames_recv_ok  = frames_received_ok;
    tx_stats.reject_crc      = reject_crc;
    tx_stats.reject_framing  = reject_framing;
    tx_stats.reject_len      = reject_len;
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

    tx_rq2_stats.reject_semantic      = 0UL;
    tx_rq2_stats.reject_len           = 0UL;
    tx_rq2_stats.unauthorized_commits = rq2_lib_accepted_semantic + rq2_lib_accepted_oversize;
    tx_rq2_stats.ro_buffers_intact    = check_ro_guards_intact() ? 1U : 0U;
    tx_rq2_stats.reserved[0]          = 0U;
    tx_rq2_stats.reserved[1]          = 0U;
    tx_rq2_stats.reserved[2]          = 0U;
}

/**
 * @brief Resets all syntactic, sequence, library rejection, and RQ2 counters at run boundaries.
 */
static void reset_benchmark_counters() {
    frames_received_ok = 0;
    reject_crc = 0;
    reject_framing = 0;
    reject_len = 0;
    reject_semantic = 0;
    silent_corruption_count = 0;
    duplicate_seq_count = 0;
    last_seq_num = 0;
    seq_gaps = 0;
    seq_missing_frames = 0;
    out_of_order_count = 0;
    max_seq_seen = 0;
    uart_overruns = 0;
    rq2_lib_accepted_semantic = 0;
    rq2_lib_accepted_oversize = 0;
    min_frame_decode_cycles = 0xFFFFFFFFUL;
    max_frame_decode_cycles = 0;
    sum_frame_decode_cycles = 0;
    max_single_byte_cycles = 0;
    current_frame_cycles = 0;
    init_ro_guards();
}

/**
 * @brief Arduino setup routine: disables WiFi RF jitter, initializes UART0 @ 921,600 baud
 *        (swapped to D7/D8), and initializes SerialTransfer (debug disabled).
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

    DatalinkSerial.setRxBufferSize(1024);
    DatalinkSerial.begin(BAUD_DATALINK);
    #if USE_UART0_SWAP
      DatalinkSerial.swap();             // GPIO 13 (D7) RX / GPIO 15 (D8) TX
    #endif
    while (DatalinkSerial.available()) {
        (void)DatalinkSerial.read();
    }

    transfer.begin(DatalinkSerial, false);

    delay(100);
    digitalWrite(PIN_STATUS_LED, HIGH);
}

/**
 * @brief Main Arduino receiver loop: profiles byte parsing via ESP.getCycleCount(),
 *        synthesizes Rule R24 ACKs, tracks sequence continuity, and serves remote stats reads.
 */
void loop() {
    if (DatalinkSerial.hasOverrun()) {
        uart_overruns++;
    }

    bool had_bytes = false;

    while (DatalinkSerial.available()) {
        had_bytes = true;
        uint8_t b = (uint8_t)DatalinkSerial.read();

        if (!warmup_passed && frames_received_ok == 0) {
            static uint8_t pre_warmup_rx_cnt = 0;
            if ((++pre_warmup_rx_cnt & 0x1FU) == 0U) {
                led_state = !led_state;
                digitalWrite(PIN_STATUS_LED, led_state ? LOW : HIGH);
            }
        }

        if (b == START_BYTE && transfer.packet.status != CONTINUE) {
            digitalWrite(PIN_RX_LATENCY_GPIO, HIGH);
        }

        // ==================== [TIMED_SECTION_START: RTT & CYCLE PROFILING] ====================
        uint32_t c_start = ESP.getCycleCount();
        (void)transfer.packet.parse(b, true);
        uint32_t byte_cycles = ESP.getCycleCount() - c_start;
        // ==================== [TIMED_SECTION_END] ====================

        current_frame_cycles += byte_cycles;
        if (byte_cycles > max_single_byte_cycles) {
            max_single_byte_cycles = byte_cycles;
        }

        int8_t status = transfer.packet.status;

        if (status == NEW_DATA) {
            uint8_t pkt_id = transfer.packet.currentPacketID();
            uint8_t p_len  = transfer.packet.bytesRead;

            // Remote Stats Read Handler (ESP32 queries 0x06, 0x0C, 0x08 via PKT_ID_REQ_STATS)
            if (pkt_id == PKT_ID_REQ_STATS && p_len == 1U) {
                uint8_t req_id = 0;
                transfer.rxObj(req_id, 0);
                current_frame_cycles = 0;
                digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                update_tx_stats_structs();
                if (req_id == PKT_ID_RX_STATS) {
                    transfer.txObj(tx_stats, 0);
                    transfer.sendData(sizeof(RxStatsPayload), PKT_ID_RX_STATS);
                } else if (req_id == PKT_ID_SEQ_STATS) {
                    transfer.txObj(tx_seq_stats, 0);
                    transfer.sendData(sizeof(SeqStatsPayload), PKT_ID_SEQ_STATS);
                } else if (req_id == PKT_ID_RQ2_STATS) {
                    transfer.txObj(tx_rq2_stats, 0);
                    transfer.sendData(sizeof(Rq2StatsPayload), PKT_ID_RQ2_STATS);
                }
                continue;
            }

            if (rq2_phase_active) {
                if (pkt_id == PKT_ID_BENCHMARK && p_len == sizeof(TestPayload)) {
                    TestPayload marker;
                    transfer.rxObj(marker, 0);
                    current_frame_cycles = 0;
                    digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                    if (marker.seq_num == SEQ_END_OF_RUN) {
                        send_ack_packet(0x00U);
                        update_tx_stats_structs();
                        rq2_phase_active = false;
                        continue;
                    }
                }
                // Record packets accepted by unmodified SerialTransfer without app-layer filtering
                if (p_len > sizeof(TestPayload)) {
                    rq2_lib_accepted_oversize++;
                } else {
                    rq2_lib_accepted_semantic++;
                }
                current_frame_cycles = 0;
                digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                send_ack_packet(0x00U);
                continue;
            }

            if (pkt_id == PKT_ID_BENCHMARK) {
                if (p_len != sizeof(TestPayload)) {
                    reject_len++;
                    current_frame_cycles = 0;
                    digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
                    continue;
                }

                TestPayload snapshot;
                uint32_t c_read = ESP.getCycleCount();
                transfer.rxObj(snapshot, 0);
                uint32_t read_cycles = ESP.getCycleCount() - c_read;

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
                    rq2_lib_accepted_semantic = 0;
                    rq2_lib_accepted_oversize = 0;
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
        } else if (status == CRC_ERROR) {
            reject_crc++;
            current_frame_cycles = 0;
            digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
        } else if (status == STALE_PACKET_ERROR || status == PAYLOAD_ERROR || status == STOP_BYTE_ERROR) {
            reject_framing++;
            current_frame_cycles = 0;
            digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
        }
    }

    if (!had_bytes) {
        transfer.packet.parse(0, false);
        if (transfer.packet.status == STALE_PACKET_ERROR) {
            reject_framing++;
            current_frame_cycles = 0;
            digitalWrite(PIN_RX_LATENCY_GPIO, LOW);
        }
    }
}

