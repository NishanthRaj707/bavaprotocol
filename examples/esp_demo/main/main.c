/*
 * SPDX-License-Identifier: GPL-3.0-only
 * BAVA Protocol v2.2.0 ESP-IDF Demo Application
 *
 * Demonstrates:
 * - Single-task UART RX ingestion + bava_tick() + bava_poll() (avoids cross-core rx_state races)
 * - Static FreeRTOS TX mutex + portMUX_TYPE SMP critical sections (zero heap allocation)
 * - Object Dictionary registration with access permissions and type flags (BAVA_PERM_* | BAVA_TYPE_*)
 * - Atomic tear-free multi-byte reads (bava_read_var)
 * - Non-blocking transmission with status checking (bava_send_write / bava_status_t)
 * - Error callback handling and periodic per-gate telemetry (bava_get_stats)
 */

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_log.h"

#include "bava.h"

#define UART_PORT_NUM      UART_NUM_1
#define TXD_PIN            (17)
#define RXD_PIN            (16)
#define BUF_SIZE           (1024)

#define VAR_ID_MOTOR_SPEED 0x01U
#define VAR_ID_SENSOR_DATA 0x02U
#define VAR_ID_DEVICE_INFO 0x03U

static const char *TAG = "BAVA_APP";

/* Static BAVA Protocol handle (688 B on ESP_PLATFORM with default BAVA_MAX_PAYLOAD=32) */
static bava_handle_t bava;

/* Registered Target Dictionary Variables */
static float motor_speed_rpm = 0.0f;
static uint32_t sensor_status_flags = 0U;
static const uint32_t firmware_build_id = 0x20261225UL; /* Read-Only build identifier */

static const char *bava_status_str(bava_status_t st) {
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

/* 1. Hardware Transmission Callback (ESP-IDF UART TX Wrapper) */
void esp32_uart_tx_cb(const uint8_t *data, uint16_t size) {
    if (data != NULL && size > 0U) {
        uart_write_bytes(UART_PORT_NUM, (const char *)data, size);
    }
}

/* 2. Error Callback for dropped packets, NACKs, and timeout events */
void bava_error_handler(uint8_t id, bava_status_t error_code) {
    ESP_LOGW(TAG, "Protocol status on ID 0x%02X: %s (0x%02X)",
             (unsigned)id, bava_status_str(error_code), (unsigned)error_code);
}

/* 3. Dedicated UART Receive + Poll/Tick Task (keeps rx_state operations single-context) */
static void uart_rx_task(void *arg) {
    (void)arg;
    uint8_t rx_buf[128];

    while (1) {
        int rx_bytes = uart_read_bytes(UART_PORT_NUM, rx_buf, sizeof(rx_buf), pdMS_TO_TICKS(10));
        for (int i = 0; i < rx_bytes; i++) {
            bava_process_byte(&bava, rx_buf[i]);
        }

        uint32_t now_ms = (uint32_t)esp_log_timestamp();
        bava_tick(&bava, now_ms);
        bava_poll(&bava);
    }
}

void app_main(void) {
    /* Configure UART Peripheral (115200 8N1) */
    const uart_config_t uart_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_driver_install(UART_PORT_NUM, BUF_SIZE * 2, 0, 0, NULL, 0);
    uart_param_config(UART_PORT_NUM, &uart_config);
    uart_set_pin(UART_PORT_NUM, TXD_PIN, RXD_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);

    /* Initialize BAVA instance and reset diagnostic counters before traffic starts */
    bava_init(&bava, esp32_uart_tx_cb);
    bava_reset_stats(&bava);
    bava_set_error_callback(&bava, bava_error_handler);

    /* Register all dictionary variables at startup prior to spawning RX/TX tasks */
    bool ok1 = bava_register_var(&bava, VAR_ID_MOTOR_SPEED, &motor_speed_rpm,
                                 (uint8_t)sizeof(motor_speed_rpm), BAVA_PERM_READ_WRITE | BAVA_TYPE_RAW);
    bool ok2 = bava_register_var(&bava, VAR_ID_SENSOR_DATA, &sensor_status_flags,
                                 (uint8_t)sizeof(sensor_status_flags), BAVA_PERM_READ_WRITE | BAVA_TYPE_U32);
    bool ok3 = bava_register_var(&bava, VAR_ID_DEVICE_INFO, (void *)&firmware_build_id,
                                 (uint8_t)sizeof(firmware_build_id), BAVA_PERM_READ_ONLY | BAVA_TYPE_U32);

    if (!ok1 || !ok2 || !ok3) {
        ESP_LOGE(TAG, "%s", "Dictionary registration failed (handle/capacity/flags)");
        return;
    }

    ESP_LOGI(TAG, "BAVA v2.2.0 online (handle=%u B). Listening on UART %d...",
             (unsigned)sizeof(bava_handle_t), UART_PORT_NUM);

    /* Dedicated RX + tick + poll task prevents cross-core rx_state races */
    xTaskCreate(uart_rx_task, "bava_rx_task", 4096, NULL, 10, NULL);

    uint32_t last_tx_time = (uint32_t)esp_log_timestamp();
    uint32_t tx_cycles = 0U;

    while (1) {
        uint32_t now_ms = (uint32_t)esp_log_timestamp();

        /* 1. Consume remote writes (clear status before atomic read) */
        if (bava_var_updated(&bava, VAR_ID_MOTOR_SPEED)) {
            bava_var_clear_update_status(&bava, VAR_ID_MOTOR_SPEED);
            float target_speed = 0.0f;
            if (bava_read_var(&bava, VAR_ID_MOTOR_SPEED, &target_speed, (uint8_t)sizeof(target_speed))) {
                ESP_LOGI(TAG, "Updated Motor Speed Target: %.2f RPM", target_speed);
            }
        }

        /* 2. Periodic Telemetry Transmission (Every 1000 ms) */
        if ((uint32_t)(now_ms - last_tx_time) >= 1000UL) {
            last_tx_time = now_ms;
            sensor_status_flags++;
            tx_cycles++;

            bava_status_t tx_status = bava_send_write(&bava, VAR_ID_SENSOR_DATA);
            if (tx_status == BAVA_STATUS_ERR_BUSY) {
                ESP_LOGW(TAG, "%s", "TX deferred: previous transaction awaiting ACK");
            } else if (tx_status != BAVA_STATUS_OK) {
                ESP_LOGE(TAG, "TX failed: %s (0x%02X)",
                         bava_status_str(tx_status), (unsigned)tx_status);
            }

            /* 3. Print per-gate diagnostics every 5 seconds */
            if ((tx_cycles % 5U) == 0U) {
                bava_gate_stats_t stats;
                bava_get_stats(&bava, &stats);
                ESP_LOGI(TAG,
                         "Stats | rx_ok=%lu ack_ok=%lu | g1=%lu g2=%lu g3=%lu crc=%lu | g5(nf=%lu sz=%lu ro=%lu) rx_to=%lu",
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

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
