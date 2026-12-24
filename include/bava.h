#ifndef BAVA_H
#define BAVA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#if defined(ESP_PLATFORM)
    #if defined(ARDUINO) && defined(__has_include) && __has_include(<Arduino.h>)
        #include <Arduino.h>
    #endif
    #include "freertos/FreeRTOS.h"
    #include "freertos/semphr.h"
    typedef uint8_t bava_crit_key_t;
#elif defined(__ZEPHYR__)
    #include <zephyr/kernel.h>
    typedef k_spinlock_key_t bava_crit_key_t;
#elif defined(__ARM_ARCH_6M__) || defined(__ARM_ARCH_7M__) || \
      defined(__ARM_ARCH_7EM__) || defined(__ARM_ARCH_8M_BASE__) || \
      defined(__ARM_ARCH_8M_MAIN__)
    typedef uint32_t bava_crit_key_t;
#elif defined(__AVR__)
    #include <avr/interrupt.h>
    typedef uint8_t bava_crit_key_t;
#else
    #if defined(ARDUINO) && defined(__has_include) && __has_include(<Arduino.h>)
        #include <Arduino.h>
    #endif
    typedef uint8_t bava_crit_key_t;
#endif

// CONFIGURATION
#ifndef BAVA_MAX_VARIABLES
#define BAVA_MAX_VARIABLES 32  // Maximum number of variables in the BAVA system
#endif

#if (BAVA_MAX_VARIABLES < 1) || (BAVA_MAX_VARIABLES > 255)
#error "BAVA_MAX_VARIABLES must be in range 1..255 (fits uint8_t var_count without wraparound)"
#endif

#ifndef BAVA_MAX_PAYLOAD
#define BAVA_MAX_PAYLOAD 32 // Maximum payload size for the bava message
#endif

#if (BAVA_MAX_PAYLOAD < 1) || (BAVA_MAX_PAYLOAD > 255)
#error "BAVA_MAX_PAYLOAD must be in range 1..255"
#endif

#if (BAVA_MAX_PAYLOAD < 255)
#define BAVA_EXCEEDS_MAX_PAYLOAD(len) ((len) > BAVA_MAX_PAYLOAD)
#else
#define BAVA_EXCEEDS_MAX_PAYLOAD(len) (false)
#endif

#ifndef BAVA_RX_TIMEOUT
#define BAVA_RX_TIMEOUT 100 // Timeout for receiving data (in ms)
#endif

#ifndef BAVA_TX_TIMEOUT
#define BAVA_TX_TIMEOUT 100 // Timeout for waiting for an acknowledgment (in ms)
#endif

#ifndef BAVA_TX_LOCK_TIMEOUT_MS
#define BAVA_TX_LOCK_TIMEOUT_MS 50U // Bounded wait timeout for RTOS TX mutex acquisition (in ms)
#endif

// BAVA COMMANDS
#define BAVA_READ 0x01       // Command to read remote variable 
#define BAVA_READ_RESP 0x81  // Response with data for the read command
#define BAVA_WRITE 0x02      // Command to write/update the remote variable
#define BAVA_WRITE_ACK 0x82  // Response for  the write command

#ifdef __cplusplus
extern "C" {
#endif

// BAVA STATUS / ERROR CODES
typedef enum
{
    BAVA_STATUS_OK                         = 0x00,
    BAVA_STATUS_ERR_RO                     = 0x01,
    BAVA_STATUS_ERR_SIZE                   = 0x02,
    BAVA_STATUS_ERR_NOT_FOUND              = 0x03,
    BAVA_STATUS_ERR_BUSY                   = 0x04,
    BAVA_STATUS_ERR_NO_CALLBACK            = 0x05,
    BAVA_STATUS_ERR_TIMEOUT                = 0x11,
    BAVA_STATUS_ERR_INVALID_PAYLOAD_LENGTH = 0x12
} bava_status_t;

#define BAVA_ERR_TIMEOUT                BAVA_STATUS_ERR_TIMEOUT
#define BAVA_ERR_INVALID_PAYLOAD_LENGTH BAVA_STATUS_ERR_INVALID_PAYLOAD_LENGTH

// PERMISSION FLAGS
#define BAVA_PERM_READ_ONLY   0x01U
#define BAVA_PERM_READ_WRITE  0x02U
#define BAVA_PERM_MASK        0x0FU

// Type metadata flags for multi-byte endianness conversion (bits 4..7)
#define BAVA_TYPE_RAW         0x00U
#define BAVA_TYPE_U16         0x10U
#define BAVA_TYPE_U32         0x20U
#define BAVA_TYPE_MASK        0xF0U

// Define the Error Callback function signature
typedef void (*bava_error_cb_t)(uint8_t id, bava_status_t error);

// BAVA TX CALLBACK user registers function to transmit framed bytes over any transport (UART, SPI, Wi-Fi, BLE, etc.)
typedef void (*bava_tx_cb_t)(const uint8_t* data, uint16_t size);

// BAVA VARIABLE STORAGE STRUCTURE
typedef struct 
{
    uint8_t id;
    void* var_ptr;
    uint8_t size;
    uint8_t permissions;
    volatile bool updated;
} bava_dict_entry_t;

// BAVA MESSAGE STRUCTURE
#define BAVA_RAW_FRAME_MAX_SIZE   (BAVA_MAX_PAYLOAD + 5U)
#define BAVA_COBS_FRAME_MAX_SIZE  (BAVA_RAW_FRAME_MAX_SIZE + (BAVA_RAW_FRAME_MAX_SIZE / 254U) + 2U)

typedef enum
{
    BAVA_STATE_WAIT_ZERO = 0,
    BAVA_STATE_WAIT_OVERHEAD,
    BAVA_STATE_READ_CMD,
    BAVA_STATE_READ_ID,
    BAVA_STATE_READ_LEN,
    BAVA_STATE_READ_PAYLOAD,
    BAVA_STATE_READ_CRC1,
    BAVA_STATE_READ_CRC2,
    BAVA_STATE_VERIFY_DELIMITER
} bava_rx_state_t;

// Per-gate diagnostic counters exposed via bava_get_stats()
typedef struct
{
    uint32_t gate1_frame_bound;   // Premature delimiter or overlong frame
    uint32_t gate2_cobs;          // Reserved / COBS structural violation
    uint32_t gate3_header;        // Invalid CMD or LEN > BAVA_MAX_PAYLOAD
    uint32_t gate4_crc;           // CRC-16/CCITT-FALSE mismatch
    uint32_t gate5_not_found;     // Unregistered variable ID
    uint32_t gate5_size;          // Payload size mismatch
    uint32_t gate5_ro;            // Write to BAVA_PERM_READ_ONLY variable
    uint32_t rx_committed_ok;     // WRITE frames committed to application RAM
    uint32_t rx_timeouts;         // RX inactivity timeouts
    uint32_t ack_ok_received;     // Outbound requests acknowledged with BAVA_STATUS_OK
} bava_gate_stats_t;

// BAVA Handle structure
typedef struct 
{
    bava_tx_cb_t tx_callback;  // user defined function to transmit data
    bava_dict_entry_t variables[BAVA_MAX_VARIABLES]; // Collection of variables stored
    uint8_t var_count;
    // Rx State Machine tracking
    volatile bava_rx_state_t rx_state;
    uint8_t rx_cmd;
    uint8_t rx_id;
    uint8_t rx_len;
    uint8_t rx_idx;                 // Tracks bytes read into the payload buffer
    uint8_t cobs_distance;
    bool is_cobs_distance_255;
    uint8_t rx_payload[BAVA_MAX_PAYLOAD];

    volatile uint8_t waiting_ack_id;       // The outbound request ID waiting for an ACK
    volatile uint8_t waiting_ack_cmd;     
    volatile bool is_waiting_ack; // Blocks new TX until true or timeout

    // Asynchronous Polling Dispatch (fixes ISR deadlock)
    volatile bool pending_ack_tx;
    volatile uint8_t pending_ack_id;
    volatile bava_status_t pending_ack_status;
    volatile bool pending_read_resp_tx;
    volatile uint8_t pending_read_resp_id;

    uint8_t tx_buffer[BAVA_RAW_FRAME_MAX_SIZE];
    uint8_t cobs_buffer[BAVA_COBS_FRAME_MAX_SIZE];

    // Timeout Tracking
    volatile uint32_t current_time_ms;  // Continuously updated by the user or millis()
    volatile uint32_t tx_timestamp;     // Records the exact time a packet was fired
    volatile uint32_t start_time;       // Records start time for RX frame timeout

    // Error Handling & Per-Gate Diagnostics
    bava_error_cb_t error_callback;
    uint16_t incoming_crc;
    uint16_t current_crc;
    bava_gate_stats_t stats;
    

#ifdef ESP_PLATFORM
    SemaphoreHandle_t tx_mutex;        // For bava_send_write
    StaticSemaphore_t tx_mutex_buffer; // Static storage for zero-heap FreeRTOS mutex
    portMUX_TYPE rx_mux;
#elif defined(__ZEPHYR__)
    struct k_mutex tx_mutex;    // Zephyr RTOS Mutex
    struct k_spinlock rx_lock;
#else
    volatile bool tx_lock;
    // Allows bare-metal devs to pass a custom delay or watchdog reset
    void (*yield_callback)(void);
    void (*enter_critical)(void); // Manual fallback for bare metal
    void (*exit_critical)(void);
#endif

} bava_handle_t;

#ifndef BAVA_CRITICAL_ENTER
static inline bava_crit_key_t bava_crit_enter_default(bava_handle_t *h)
{
    #if defined(ESP_PLATFORM)
        if (h == NULL) {
            return 0U;
        }
        portENTER_CRITICAL_SAFE(&h->rx_mux);
        return 0U;
    #elif defined(__ZEPHYR__)
        if (h == NULL) {
            bava_crit_key_t empty_key = {0};
            return empty_key;
        }
        return k_spin_lock(&h->rx_lock);
    #elif defined(__ARM_ARCH_6M__) || defined(__ARM_ARCH_7M__) || \
        defined(__ARM_ARCH_7EM__) || defined(__ARM_ARCH_8M_BASE__) || \
        defined(__ARM_ARCH_8M_MAIN__)
        (void)h;
        uint32_t primask;
        __asm__ volatile ("mrs %0, primask\n\tcpsid i" : "=r" (primask) :: "memory");
        return primask;
    #elif defined(__AVR__)
        (void)h;
        uint8_t sreg = SREG;
        cli();
        return sreg;
    #elif defined(ARDUINO)
        (void)h;
        noInterrupts();
        return 0U;
    #else
        if (h != NULL && h->enter_critical != NULL) {
            h->enter_critical();
        }
        return 0U;
    #endif
}

static inline void bava_crit_exit_default(bava_handle_t *h, bava_crit_key_t key)
{
    #if defined(ESP_PLATFORM)
        (void)key;
        if (h != NULL) {
            portEXIT_CRITICAL_SAFE(&h->rx_mux);
        }
    #elif defined(__ZEPHYR__)
        if (h != NULL) {
            k_spin_unlock(&h->rx_lock, key);
        }
    #elif defined(__ARM_ARCH_6M__) || defined(__ARM_ARCH_7M__) || \
        defined(__ARM_ARCH_7EM__) || defined(__ARM_ARCH_8M_BASE__) || \
        defined(__ARM_ARCH_8M_MAIN__)
        (void)h;
        __asm__ volatile ("msr primask, %0" :: "r" (key) : "memory");
    #elif defined(__AVR__)
        (void)h;
        SREG = key;
    #elif defined(ARDUINO)
        (void)h;
        (void)key;
        interrupts();
    #else
        (void)key;
        if (h != NULL && h->exit_critical != NULL) {
            h->exit_critical();
        }
    #endif
}

#define BAVA_CRITICAL_ENTER(h)      bava_crit_enter_default((h))
#define BAVA_CRITICAL_EXIT(h, key)  bava_crit_exit_default((h), (key))
#elif !defined(BAVA_CRITICAL_EXIT)
#error "BAVA_CRITICAL_EXIT must be defined when overriding BAVA_CRITICAL_ENTER"
#endif

// PORTABLE ENDIANNESS HELPERS (Directive 6: No POSIX socket dependence)
#if defined(BAVA_BIG_ENDIAN) && defined(BAVA_LITTLE_ENDIAN)
#error "Define only one of BAVA_BIG_ENDIAN or BAVA_LITTLE_ENDIAN"
#endif

#if defined(BAVA_BIG_ENDIAN) || \
    (defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)) || \
    defined(__BIG_ENDIAN__) || defined(_BIG_ENDIAN)
static inline uint16_t bava_htons(uint16_t val) {
    return val;
}

static inline uint32_t bava_htonl(uint32_t val) {
    return val;
}
#elif defined(BAVA_LITTLE_ENDIAN) || \
      (defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)) || \
      defined(__LITTLE_ENDIAN__) || defined(_LITTLE_ENDIAN)
static inline uint16_t bava_htons(uint16_t val) {
    return (uint16_t)(((uint16_t)(val << 8U)) | ((uint16_t)(val >> 8U)));
}

static inline uint32_t bava_htonl(uint32_t val) {
    return (uint32_t)((((uint32_t)val << 24U) & 0xFF000000UL) |
                      (((uint32_t)val <<  8U) & 0x00FF0000UL) |
                      (((uint32_t)val >>  8U) & 0x0000FF00UL) |
                      (((uint32_t)val >> 24U) & 0x000000FFUL));
}
#else
#error "Unable to detect target endianness; define BAVA_LITTLE_ENDIAN or BAVA_BIG_ENDIAN"
#endif

#define bava_ntohs(x) bava_htons(x)
#define bava_ntohl(x) bava_htonl(x)

// PUBLIC API
void bava_tick(bava_handle_t* bava_handle, uint32_t system_tick_ms);
void bava_init(bava_handle_t* bava_handle, bava_tx_cb_t bava_tx_callback);
bool bava_register_var(bava_handle_t* bava_handle, uint8_t id, void* variable_pointer, uint8_t variable_size, uint8_t permissions);
void bava_set_error_callback(bava_handle_t* bava_handle, bava_error_cb_t error_callback);

// Non-blocking stream byte parser: feed incoming bytes from any transport (UART, SPI, Wi-Fi, BLE, etc.)
void bava_process_byte(bava_handle_t *bava_handle, uint8_t byte);
void bava_poll(bava_handle_t* bava_handle);
bool bava_read_var(bava_handle_t* bava_handle, uint8_t id, void* dest_buf, uint8_t size);
bava_status_t bava_send_write(bava_handle_t* bava_handle, uint8_t id);
bava_status_t bava_send_raw_write(bava_handle_t* bava_handle, uint8_t id, const uint8_t* pointer, uint8_t len);
bava_status_t bava_send_read(bava_handle_t* bava_handle, uint8_t id);
bool bava_var_updated(bava_handle_t* bava_handle, uint8_t id);
void bava_var_clear_update_status(bava_handle_t* bava_handle, uint8_t id);
void bava_get_stats(const bava_handle_t* bava_handle, bava_gate_stats_t* out_stats);
void bava_reset_stats(bava_handle_t* bava_handle);

#ifdef __cplusplus
}
#endif

#endif // BAVA_H