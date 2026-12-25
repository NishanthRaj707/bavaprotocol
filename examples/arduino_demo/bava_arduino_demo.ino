/**
 * @file bava_arduino_demo.ino
 * @brief BAVA v2.2.0 Point-to-Point (P2P) UART Example Sketch for Arduino
 * @details Demonstrates:
 *          - Hardware TX callback over Serial (bava_tx_cb_t)
 *          - Non-blocking byte-by-byte RX streaming (bava_process_byte)
 *          - ISR-safe asynchronous polling architecture (bava_poll)
 *          - Object Dictionary registration with masked permissions & type flags
 *          - Tear-free multi-byte variable reads (bava_read_var)
 *          - Non-blocking error/status tracking & bava_get_stats() inspection
 *          - Periodic transmission guarded against re-entrancy (bava_send_write)
 *
 * Note: Build by copying include/bava.h and src/*.c into this sketch directory
 * (or pointing Arduino's include path to include/ and compiling src/*.c).
 * HardwareSerial (`Serial`) carries binary COBS frames here, so keep debug prints
 * off `Serial` (use `Serial1`, an LED, or SWO/RTT on single-UART boards).
 *
 * @project repo -> github.com/NishanthRaj707/bavaprotocol
 */

#include <Arduino.h>
#include "bava.h"

// Variable ID definitions (register all variables at startup before RX/TX starts)
#define VAR_ID_TELEMETRY   0x01U  // Read-Write: 8-bit counter / status (RAW)
#define VAR_ID_SENSOR_DATA 0x02U  // Read-Write: 32-bit network-order unsigned scalar
#define VAR_ID_DEVICE_INFO 0x03U  // Read-Only: 16-bit hardware/protocol version tag

// Global BAVA Protocol Handle
static bava_handle_t bava_handle;

// Target Dictionary Variables
static uint8_t        sys_telemetry  = 1U;
static uint32_t       sensor_reading = 1000UL;
static const uint16_t hw_revision    = 0x0220U; // v2.2.0 (Read-Only)

// Timing & diagnostic state trackers (non-blocking, safe on binary Serial link)
static uint32_t last_tx_ms    = 0UL;
static uint32_t last_stats_ms = 0UL;
static volatile uint8_t       last_error_id     = 0U;
static volatile bava_status_t last_error_status = BAVA_STATUS_OK;
static volatile uint32_t      error_event_count = 0UL;
static bava_gate_stats_t      latest_stats;

/**
 * @brief Hardware transmit callback required by BAVA Protocol.
 * @param data Pointer to COBS-encoded byte stream ready for wire transmission.
 * @param size Number of bytes to transmit.
 */
void arduino_bava_tx(const uint8_t* data, uint16_t size) {
    if (data != NULL && size > 0U) {
        Serial.write(data, size);
    }
}

/**
 * @brief Error and timeout callback triggered by BAVA protocol stack.
 *        Runs outside BAVA's internal critical sections; keep non-blocking if
 *        bava_process_byte() is called from a UART RX interrupt.
 * @param id    Variable ID associated with the error (or 0 for RX timeout).
 * @param error Exact bava_status_t reason code:
 *              - 0x01 BAVA_STATUS_ERR_RO: Remote write/READ_RESP to read-only variable
 *              - 0x02 BAVA_STATUS_ERR_SIZE: Payload length mismatch
 *              - 0x03 BAVA_STATUS_ERR_NOT_FOUND: Unregistered variable ID
 *              - 0x04 BAVA_STATUS_ERR_BUSY: Pending transaction awaiting ACK or TX lock busy
 *              - 0x05 BAVA_STATUS_ERR_NO_CALLBACK: tx_callback is NULL
 *              - 0x11 BAVA_STATUS_ERR_TIMEOUT: TX ACK or RX inactivity timeout
 *              - 0x12 BAVA_STATUS_ERR_INVALID_PAYLOAD_LENGTH: Oversize frame or empty WRITE_ACK
 */
void arduino_bava_error_cb(uint8_t id, bava_status_t error) {
    last_error_id = id;
    last_error_status = error;
    error_event_count++;
}

static void toggle_status_led(void) {
#ifdef LED_BUILTIN
    digitalWrite(LED_BUILTIN, !digitalRead(LED_BUILTIN));
#endif
}

void setup() {
#ifdef LED_BUILTIN
    pinMode(LED_BUILTIN, OUTPUT);
    digitalWrite(LED_BUILTIN, LOW);
#endif

    // 1. Initialize Hardware Serial (115200 8N1) for binary BAVA frames
    Serial.begin(115200);
    while (!Serial && millis() < 2000UL) {
        ;
    }

    // 2. Initialize BAVA Protocol Handle with Hardware TX Callback
    bava_init(&bava_handle, arduino_bava_tx);
    bava_reset_stats(&bava_handle);

    // 3. Register Protocol Error Callback
    bava_set_error_callback(&bava_handle, arduino_bava_error_cb);

    // 4. Register Dictionary Variables before starting RX/TX traffic
    bool ok1 = bava_register_var(&bava_handle, VAR_ID_TELEMETRY,
                                 &sys_telemetry, (uint8_t)sizeof(sys_telemetry),
                                 BAVA_PERM_READ_WRITE | BAVA_TYPE_RAW);
    bool ok2 = bava_register_var(&bava_handle, VAR_ID_SENSOR_DATA,
                                 &sensor_reading, (uint8_t)sizeof(sensor_reading),
                                 BAVA_PERM_READ_WRITE | BAVA_TYPE_U32);
    // Device Info: Read-Only + BAVA_TYPE_U16 (enforces Gate 5 RO check across type flags)
    bool ok3 = bava_register_var(&bava_handle, VAR_ID_DEVICE_INFO,
                                 (void*)&hw_revision, (uint8_t)sizeof(hw_revision),
                                 BAVA_PERM_READ_ONLY | BAVA_TYPE_U16);

    if (!ok1 || !ok2 || !ok3) {
        // Registration failed: duplicate ID, size limit exceeded, invalid flags, or full table
        while (1) {
            toggle_status_led();
            delay(100);
        }
    }
}

void loop() {
    // 1. Stream incoming Serial bytes into BAVA State Machine Parser
    while (Serial.available() > 0) {
        uint8_t incoming_byte = (uint8_t)Serial.read();
        bava_process_byte(&bava_handle, incoming_byte);
    }

    // 2. Service tick and dispatch pending ACKs/responses + RX timeout checks in same context
    bava_tick(&bava_handle, millis());
    bava_poll(&bava_handle);

    // 3. Consume updated dictionary variable (clear before reading to avoid missing concurrent commits)
    if (bava_var_updated(&bava_handle, VAR_ID_SENSOR_DATA)) {
        bava_var_clear_update_status(&bava_handle, VAR_ID_SENSOR_DATA);

        uint32_t safe_sensor_val = 0UL;
        if (bava_read_var(&bava_handle, VAR_ID_SENSOR_DATA, &safe_sensor_val, (uint8_t)sizeof(safe_sensor_val))) {
            (void)safe_sensor_val;
            toggle_status_led();
        }
    }

    // 4. Non-blocking periodic transmission (Every 100 ms)
    uint32_t current_ms = millis();
    if ((uint32_t)(current_ms - last_tx_ms) >= 100UL) {
        last_tx_ms = current_ms;

        if (sys_telemetry < 254U) {
            sys_telemetry++;
        } else {
            sys_telemetry = 1U;
        }

        bava_status_t tx_status = bava_send_write(&bava_handle, VAR_ID_TELEMETRY);
        switch (tx_status) {
            case BAVA_STATUS_OK:
                break;
            case BAVA_STATUS_ERR_BUSY:
                // Previous transaction still awaiting ACK or TX lock is busy
                break;
            case BAVA_STATUS_ERR_NO_CALLBACK:
            case BAVA_STATUS_ERR_NOT_FOUND:
            case BAVA_STATUS_ERR_SIZE:
            default:
                last_error_id = VAR_ID_TELEMETRY;
                last_error_status = tx_status;
                break;
        }
    }

    // 5. Snapshot per-gate protocol diagnostics via public API every 5 seconds
    if ((uint32_t)(current_ms - last_stats_ms) >= 5000UL) {
        last_stats_ms = current_ms;
        bava_get_stats(&bava_handle, &latest_stats);
        (void)error_event_count;
    }
}
