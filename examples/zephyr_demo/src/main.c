/*
 * SPDX-License-Identifier: GPL-3.0-only
 * BAVA Protocol v2.2.0 Zephyr RTOS Demo Application
 *
 * Demonstrates:
 * - Non-blocking UART streaming byte parser (bava_process_byte)
 * - Single-thread bava_poll() & bava_tick() lifecycle using k_uptime_get_32()
 * - Object Dictionary multi-variable synchronization with masked access + type flags
 * - Cross-thread / ISR tear-free reads under Zephyr k_spin_lock (bava_read_var)
 * - Non-blocking transmission with status inspection (bava_send_write / bava_status_t)
 * - Error callback handling and periodic per-gate diagnostics (bava_get_stats)
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/printk.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "bava.h"

/* ========================================================================== */
/*                   OBJECT DICTIONARY PAYLOAD DEFINITION                     */
/* ========================================================================== */

#define BAVA_ID_TELEMETRY    0x01U
#define BAVA_ID_SYS_CONTROL  0x02U
#define BAVA_ID_CALIBRATION  0x03U

/* Note: Single-UART boards share zephyr_console between printk logs and COBS frames;
 * switch BAVA_UART_NODE to a dedicated UART (e.g. DT_NODELABEL(uart1)) in production. */
#define BAVA_UART_NODE       DT_CHOSEN(zephyr_console)

/* Packed multi-variable telemetry payload structure (11 bytes, byte-exact BAVA_TYPE_RAW) */
typedef struct __attribute__((packed)) {
    uint32_t temperature_mC; /* Temperature in millidegrees Celsius (e.g., 25400 = 25.4 C) */
    uint32_t humidity_ppm;   /* Relative humidity in ppm (e.g., 55000 = 55.0 %) */
    uint16_t pressure_hPa;   /* Barometric pressure in hPa (e.g., 1013 hPa) */
    uint8_t  system_status;  /* System status bitfield flags */
} sensor_telemetry_t;

/* ========================================================================== */
/*                      GLOBAL HANDLES & UART DRIVER                          */
/* ========================================================================== */

static bava_handle_t bava_handle;
static const struct device *const uart_dev = DEVICE_DT_GET(BAVA_UART_NODE);

static const char *bava_status_str(bava_status_t st)
{
    switch (st) {
        case BAVA_STATUS_OK:                         return "OK";
        case BAVA_STATUS_ERR_RO:                     return "ERR_RO";
        case BAVA_STATUS_ERR_SIZE:                   return "ERR_SIZE";
        case BAVA_STATUS_ERR_NOT_FOUND:              return "ERR_NOT_FOUND";
        case BAVA_STATUS_ERR_BUSY:                   return "ERR_BUSY";
        case BAVA_STATUS_ERR_NO_CALLBACK:            return "ERR_NO_CALLBACK";
        case BAVA_STATUS_ERR_TIMEOUT:                return "ERR_TIMEOUT";
        case BAVA_STATUS_ERR_INVALID_PAYLOAD_LENGTH: return "ERR_INVALID_PAYLOAD_LENGTH";
        default:                                     return "ERR_UNKNOWN";
    }
}

/* ========================================================================== */
/*                   BAVA HARDWARE CALLBACK IMPLEMENTATIONS                    */
/* ========================================================================== */

/**
 * @brief Hardware Transmission Callback required by BAVA Protocol.
 * Transmits COBS-encoded CRC-16 binary frames over the Zephyr UART peripheral.
 */
static void zephyr_uart_tx_callback(const uint8_t *data, uint16_t size)
{
    if (!device_is_ready(uart_dev) || data == NULL) {
        return;
    }
    for (uint16_t i = 0U; i < size; i++) {
        uart_poll_out(uart_dev, data[i]);
    }
}

/**
 * @brief Error Callback for unacknowledged timeout events or packet errors.
 */
static void bava_error_callback(uint8_t id, bava_status_t error_code)
{
    printk("[BAVA ERROR] Variable ID 0x%02X triggered %s (0x%02X)\n",
           (unsigned)id, bava_status_str(error_code), (unsigned)error_code);
}

/**
 * @brief Polls incoming stream bytes from the Zephyr UART device and feeds them
 * into BAVA's non-blocking five-gate state machine parser (bava_process_byte).
 */
static void process_uart_rx(void)
{
    unsigned char rx_byte;
    while (uart_poll_in(uart_dev, &rx_byte) == 0) {
        bava_process_byte(&bava_handle, (uint8_t)rx_byte);
    }
}

/* ========================================================================== */
/*                           APPLICATION MAIN LOOP                            */
/* ========================================================================== */

int main(void)
{
    printk("==================================================\n");
    printk("   BAVA Protocol v2.2.0 Zephyr RTOS Demo          \n");
    printk("==================================================\n");

    if (!device_is_ready(uart_dev)) {
        printk("Error: Console UART device driver is not ready!\n");
        return 0;
    }

    if (sizeof(sensor_telemetry_t) > BAVA_MAX_PAYLOAD) {
        printk("Error: sensor_telemetry_t exceeds BAVA_MAX_PAYLOAD (%u)\n",
               (unsigned)BAVA_MAX_PAYLOAD);
        return 0;
    }

    /* 1. Initialize BAVA instance, reset diagnostics, and register error callback */
    bava_init(&bava_handle, zephyr_uart_tx_callback);
    bava_reset_stats(&bava_handle);
    bava_set_error_callback(&bava_handle, bava_error_callback);

    /* 2. Register all Object Dictionary variables at startup prior to RX/TX traffic */
    static sensor_telemetry_t local_telemetry = {
        .temperature_mC = 25400U,
        .humidity_ppm   = 55000U,
        .pressure_hPa   = 1013U,
        .system_status  = 0x01U
    };
    static uint32_t control_command = 0U;
    static const uint32_t factory_cal_offset = 1042U; /* Read-Only calibration value */

    bool ok1 = bava_register_var(&bava_handle, BAVA_ID_TELEMETRY,
                                 &local_telemetry, (uint8_t)sizeof(local_telemetry),
                                 BAVA_PERM_READ_WRITE | BAVA_TYPE_RAW);
    bool ok2 = bava_register_var(&bava_handle, BAVA_ID_SYS_CONTROL,
                                 &control_command, (uint8_t)sizeof(control_command),
                                 BAVA_PERM_READ_WRITE | BAVA_TYPE_U32);
    /* Read-Only + BAVA_TYPE_U32: validates masked Gate 5 RO enforcement across type flags */
    bool ok3 = bava_register_var(&bava_handle, BAVA_ID_CALIBRATION,
                                 (void *)&factory_cal_offset, (uint8_t)sizeof(factory_cal_offset),
                                 BAVA_PERM_READ_ONLY | BAVA_TYPE_U32);

    if (!ok1 || !ok2 || !ok3) {
        printk("[BAVA FATAL] Variable registration failed!\n");
        return 0;
    }

    printk("Object Dictionary ready (Telemetry ID 0x%02X: %u B, handle: %u B).\n",
           BAVA_ID_TELEMETRY, (unsigned)sizeof(local_telemetry), (unsigned)sizeof(bava_handle_t));

    uint32_t iteration = 0U;
    uint32_t last_tx_ms = k_uptime_get_32();

    while (1) {
        uint32_t now_ms = k_uptime_get_32();

        /* 1. Advance timer, ingest RX stream, and poll replies in one task context */
        bava_tick(&bava_handle, now_ms);
        process_uart_rx();
        bava_poll(&bava_handle);

        /* 2. Consume remote writes (clear status before tear-free k_spin_lock read) */
        if (bava_var_updated(&bava_handle, BAVA_ID_TELEMETRY)) {
            bava_var_clear_update_status(&bava_handle, BAVA_ID_TELEMETRY);
            sensor_telemetry_t rx_snapshot;
            if (bava_read_var(&bava_handle, BAVA_ID_TELEMETRY, &rx_snapshot, (uint8_t)sizeof(rx_snapshot))) {
                printk("[BAVA RX EVENT] Telemetry updated remotely!\n");
                printk("  -> Temp: %u.%03u deg C | Hum: %u.%03u %% | Press: %u hPa | Status: 0x%02X\n",
                       rx_snapshot.temperature_mC / 1000U, rx_snapshot.temperature_mC % 1000U,
                       rx_snapshot.humidity_ppm / 1000U, rx_snapshot.humidity_ppm % 1000U,
                       (unsigned)rx_snapshot.pressure_hPa, (unsigned)rx_snapshot.system_status);
            }
        }

        /* 3. Periodically transmit updated telemetry frame (Every 1000 ms) */
        if ((uint32_t)(now_ms - last_tx_ms) >= 1000U) {
            last_tx_ms = now_ms;

            local_telemetry.temperature_mC += 100U;
            local_telemetry.system_status   = ((iteration % 2U) == 0U) ? 0x01U : 0x02U;

            bava_status_t tx_status = bava_send_write(&bava_handle, BAVA_ID_TELEMETRY);
            if (tx_status == BAVA_STATUS_ERR_BUSY) {
                printk("[BAVA TX] Deferred: previous transaction still awaiting ACK\n");
            } else if (tx_status != BAVA_STATUS_OK) {
                printk("[BAVA TX] Transmission failed: %s (0x%02X)\n",
                       bava_status_str(tx_status), (unsigned)tx_status);
            }

            iteration++;

            /* 4. Report per-gate diagnostics every 10 seconds */
            if ((iteration % 10U) == 0U) {
                bava_gate_stats_t stats;
                bava_get_stats(&bava_handle, &stats);
                printk("[BAVA STATS] rx_ok=%lu ack_ok=%lu g1=%lu g2=%lu g3=%lu crc=%lu g5=(nf:%lu sz:%lu ro:%lu) to=%lu\n",
                       (unsigned long)stats.rx_committed_ok,
                       (unsigned long)stats.ack_ok_received,
                       (unsigned long)stats.gate1_frame_bound,
                       (unsigned long)stats.gate2_cobs,
                       (unsigned long)stats.gate3_header,
                       (unsigned long)stats.gate4_crc,
                       (unsigned long)stats.gate5_not_found,
                       (unsigned long)stats.gate5_size,
                       (unsigned long)stats.gate5_ro,
                       (unsigned long)stats.rx_timeouts);
            }
        }

        k_msleep(10);
    }

    return 0;
}
