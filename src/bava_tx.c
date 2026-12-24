#include "bava.h"
#include <string.h>

extern uint16_t bava_crc_update(uint16_t crc, uint8_t data);
void bava_cmd_write_ack(bava_handle_t* bava_handle, uint8_t id, bava_status_t status);
void bava_cmd_read_request(bava_handle_t* bava_handle, uint8_t id);

static inline bool bava_tx_lock(bava_handle_t *bava_handle)
{
    if (bava_handle == NULL)
    {
        return false;
    }

#ifdef ESP_PLATFORM
    if (bava_handle->tx_mutex == NULL)
    {
        return false;
    }
    BaseType_t ret = xSemaphoreTake(bava_handle->tx_mutex, pdMS_TO_TICKS(BAVA_TX_LOCK_TIMEOUT_MS));
    return (ret == pdTRUE);

#elif defined(__ZEPHYR__)
    int ret = k_mutex_lock(&bava_handle->tx_mutex, K_MSEC(BAVA_TX_LOCK_TIMEOUT_MS));
    return (ret == 0);

#else
    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    bool acquired = !bava_handle->tx_lock;
    if (acquired)
    {
        bava_handle->tx_lock = true;
    }
    BAVA_CRITICAL_EXIT(bava_handle, key);

    return acquired;
#endif
}

static inline void bava_tx_unlock(bava_handle_t *bava_handle)
{
    if (bava_handle == NULL)
    {
        return;
    }

#ifdef ESP_PLATFORM
    if (bava_handle->tx_mutex != NULL)
    {
        xSemaphoreGive(bava_handle->tx_mutex);
    }
#elif defined(__ZEPHYR__)
    k_mutex_unlock(&bava_handle->tx_mutex);
#else
    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    bava_handle->tx_lock = false;
    BAVA_CRITICAL_EXIT(bava_handle, key);
#endif
}

//COBS encoding function
static size_t tx_cobs_encode(bava_handle_t* bava_handle, size_t raw_length)
{
    uint8_t* src = bava_handle->tx_buffer;
    uint8_t* dest = bava_handle->cobs_buffer;

    size_t read_idx = 0U;
    size_t write_idx = 1U;
    size_t code = 1U;
    size_t code_idx = 0U;

    while(read_idx < raw_length)
    {
        if(src[read_idx] == 0x00U)
        {
             dest[code_idx] = (uint8_t)code;
             code = 1U;
             code_idx = write_idx++;
        }
        else{
            dest[write_idx++] = src[read_idx];
            code++;
            
            if(code == 0xFFU)
            {
                dest[code_idx] = (uint8_t)code;
                code = 1U;
                code_idx = write_idx++;
            }
        }

        read_idx++;
    }
    dest[code_idx] = (uint8_t)code;
    dest[write_idx++] = 0x00U;

    return write_idx;
}

/* Atomically snapshot registered variable bytes directly into tx_buffer payload slot
 * under critical section (0 extra stack bytes, 0 extra copy, tear-free for RAW/U16/U32). */
static bool bava_snapshot_var_to_tx_buf(bava_handle_t* bava_handle, uint8_t id, uint8_t* dst, uint8_t* out_len)
{
    for (uint8_t i = 0U; i < bava_handle->var_count; i++)
    {
        if (bava_handle->variables[i].id == id)
        {
            uint8_t len = bava_handle->variables[i].size;
            const void* var_ptr = bava_handle->variables[i].var_ptr;
            if (var_ptr == NULL || BAVA_EXCEEDS_MAX_PAYLOAD(len))
            {
                return false;
            }

            uint8_t type_flag = (uint8_t)(bava_handle->variables[i].permissions & BAVA_TYPE_MASK);

            bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
            memcpy(dst, var_ptr, (size_t)len);
            BAVA_CRITICAL_EXIT(bava_handle, key);

            if (type_flag == BAVA_TYPE_U16 && len == 2U)
            {
                uint16_t temp_val;
                memcpy(&temp_val, dst, sizeof(temp_val));
                temp_val = bava_htons(temp_val);
                memcpy(dst, &temp_val, sizeof(temp_val));
            }
            else if (type_flag == BAVA_TYPE_U32 && len == 4U)
            {
                uint32_t temp_val;
                memcpy(&temp_val, dst, sizeof(temp_val));
                temp_val = bava_htonl(temp_val);
                memcpy(dst, &temp_val, sizeof(temp_val));
            }

            *out_len = len;
            return true;
        }
    }
    return false;
}

static bava_status_t bava_internal_send_packet(bava_handle_t *bava_handle, uint8_t cmd, uint8_t id, const uint8_t *payload, uint8_t len, bool from_dict)
{
    if (bava_handle == NULL)
    {
        return BAVA_STATUS_ERR_NOT_FOUND;
    }

    if (bava_handle->tx_callback == NULL)
    {
        return BAVA_STATUS_ERR_NO_CALLBACK;
    }

    bool expects_ack = ((cmd == BAVA_WRITE) || (cmd == BAVA_READ));

    // 1. Acquire Centralized Hardware TX Lock BEFORE touching shared tx_buffer
    if (!bava_tx_lock(bava_handle))
    {
        return BAVA_STATUS_ERR_BUSY;
    }

    // Re-entrancy guard: if already awaiting an ACK, release TX lock before returning busy
    if (expects_ack)
    {
        bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
        bool busy = bava_handle->is_waiting_ack;
        BAVA_CRITICAL_EXIT(bava_handle, key);

        if (busy)
        {
            bava_tx_unlock(bava_handle);
            return BAVA_STATUS_ERR_BUSY;
        }
    }

    uint8_t payload_size = 0U;
    if (from_dict)
    {
        if (!bava_snapshot_var_to_tx_buf(bava_handle, id, &bava_handle->tx_buffer[3], &payload_size))
        {
            if (cmd != BAVA_READ_RESP)
            {
                bava_tx_unlock(bava_handle);
                return BAVA_STATUS_ERR_NOT_FOUND;
            }
            // ID not found in dictionary (fixes BUG-H06): send empty READ_RESP (len = 0)
            payload_size = 0U;
        }
    }
    else
    {
        if (payload != NULL && BAVA_EXCEEDS_MAX_PAYLOAD(len))
        {
            bava_tx_unlock(bava_handle);
            return BAVA_STATUS_ERR_SIZE;
        }
        // Validate that if payload == NULL, payload_size is forced to 0 (fixes BUG-H07)
        payload_size = (payload == NULL) ? 0U : len;
    }

    uint16_t tx_idx = 0U;
    bava_handle->tx_buffer[tx_idx++] = cmd;
    bava_handle->tx_buffer[tx_idx++] = id;
    bava_handle->tx_buffer[tx_idx++] = payload_size;

    // Step-by-step CRC calculation matching RX engine in bava_state.c
    uint16_t crc = 0xFFFFU;
    crc = bava_crc_update(crc, cmd);
    crc = bava_crc_update(crc, id);
    crc = bava_crc_update(crc, payload_size);

    for (uint8_t i = 0U; i < payload_size; i++)
    {
        if (!from_dict)
        {
            bava_handle->tx_buffer[tx_idx] = payload[i];
        }
        crc = bava_crc_update(crc, bava_handle->tx_buffer[tx_idx++]);
    }

    uint8_t crc_low = (uint8_t)(crc & 0xFFU);
    uint8_t crc_high = (uint8_t)((crc >> 8U) & 0xFFU);

    bava_handle->tx_buffer[tx_idx++] = crc_low;
    bava_handle->tx_buffer[tx_idx++] = crc_high;

    // Pass to the COBS function
    size_t cobs_len = tx_cobs_encode(bava_handle, tx_idx);

    // FIX BUG-H02 & BUG-H03: Arm the ACK expectation BEFORE invoking hardware TX callback.
    // Read 32-bit current_time_ms within IRQ critical section to avoid tearing on 8-bit/16-bit MCUs.
    if (expects_ack)
    {
        uint32_t now_ms;
        bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
        now_ms = bava_handle->current_time_ms;
        
        bava_handle->waiting_ack_id = id;
        bava_handle->waiting_ack_cmd = cmd;
        bava_handle->tx_timestamp = now_ms;
        bava_handle->is_waiting_ack = true;

        BAVA_CRITICAL_EXIT(bava_handle,key);
    }

    // Hardware Transmission Callback execution while safely locked
    bava_handle->tx_callback(bava_handle->cobs_buffer, (uint16_t)cobs_len);

    // 2. Release Centralized Hardware TX Lock AFTER transmission finishes
    bava_tx_unlock(bava_handle);
    return BAVA_STATUS_OK;
}

static inline void bava_check_rx_timeout(bava_handle_t* bava_handle)
{
    bool timed_out = false;

    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    if ((bava_handle->rx_state != BAVA_STATE_WAIT_OVERHEAD) &&
        ((bava_handle->current_time_ms - bava_handle->start_time) >= BAVA_RX_TIMEOUT))
    {
        bava_handle->rx_state = BAVA_STATE_WAIT_OVERHEAD;
        bava_handle->is_cobs_distance_255 = false;
        bava_handle->stats.rx_timeouts++;
        timed_out = true;
    }
    BAVA_CRITICAL_EXIT(bava_handle, key);

    if (timed_out && (bava_handle->error_callback != NULL))
    {
        bava_handle->error_callback(0U, BAVA_STATUS_ERR_TIMEOUT);
    }
}

void bava_poll(bava_handle_t* bava_handle)
{
    if (bava_handle == NULL)
    {
        return;
    }

    // 1. Proactive RX Frame Inactivity Timeout Check (fixes BUG-K06 & BUG-H08)
    bava_check_rx_timeout(bava_handle);

    // 2. Asynchronous Polling Dispatch (atomic read of pending flags outside ISR)
    bool do_ack = false;
    uint8_t ack_id = 0;
    bava_status_t ack_status = BAVA_STATUS_OK;

    bool do_read_resp = false;
    uint8_t read_id = 0;

    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    if (bava_handle->pending_ack_tx)
    {
        do_ack = true;
        ack_id = bava_handle->pending_ack_id;
        ack_status = bava_handle->pending_ack_status;
        bava_handle->pending_ack_tx = false;
    }
    if (bava_handle->pending_read_resp_tx)
    {
        do_read_resp = true;
        read_id = bava_handle->pending_read_resp_id;
        bava_handle->pending_read_resp_tx = false;
    }
    BAVA_CRITICAL_EXIT(bava_handle,key);

    if (do_ack)
    {
        bava_cmd_write_ack(bava_handle, ack_id, ack_status);
    }

    if (do_read_resp)
    {
        bava_cmd_read_request(bava_handle, read_id);
    }
}

void bava_tick(bava_handle_t* bava_handle, uint32_t system_tick_ms)
{
    if (bava_handle == NULL)
    {
        return;
    }

    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    bava_handle->current_time_ms = system_tick_ms;
    BAVA_CRITICAL_EXIT(bava_handle, key);

    bava_check_rx_timeout(bava_handle);

    bool timed_out = false;
    uint8_t waiting_id = 0U;

    key = BAVA_CRITICAL_ENTER(bava_handle);
    if (bava_handle->is_waiting_ack && ((system_tick_ms - bava_handle->tx_timestamp) >= BAVA_TX_TIMEOUT))
    {
        waiting_id = bava_handle->waiting_ack_id;
        bava_handle->is_waiting_ack = false;
        timed_out = true;
    }
    BAVA_CRITICAL_EXIT(bava_handle, key);

    if (timed_out && (bava_handle->error_callback != NULL))
    {
        bava_handle->error_callback(waiting_id, BAVA_STATUS_ERR_TIMEOUT);
    }
}

bava_status_t bava_send_write(bava_handle_t* bava_handle, uint8_t id)
{
    if (bava_handle == NULL)
    {
        return BAVA_STATUS_ERR_NOT_FOUND;
    }

    // Guard against transaction re-entrancy overwrite (BUG-H04)
    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    bool busy = bava_handle->is_waiting_ack;
    BAVA_CRITICAL_EXIT(bava_handle, key);
    if (busy)
    {
        return BAVA_STATUS_ERR_BUSY;
    }

    return bava_internal_send_packet(bava_handle, BAVA_WRITE, id, NULL, 0U, true);
}

bava_status_t bava_send_read(bava_handle_t* bava_handle, uint8_t id)
{
    if (bava_handle == NULL)
    {
        return BAVA_STATUS_ERR_NOT_FOUND;
    }
    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    // Guard against transaction re-entrancy overwrite (BUG-H04)
    if (bava_handle->is_waiting_ack)
    {
        BAVA_CRITICAL_EXIT(bava_handle, key);
        return BAVA_STATUS_ERR_BUSY;
    }

    BAVA_CRITICAL_EXIT(bava_handle, key);

    bool found = false;
    for (uint8_t i = 0U; i < bava_handle->var_count; i++)
    {
        if (bava_handle->variables[i].id == id)
        {
            found = true;
            break;
        }
    }
    if (!found)
    {
        return BAVA_STATUS_ERR_NOT_FOUND;
    }

    return bava_internal_send_packet(bava_handle, BAVA_READ, id, NULL, 0U, false);
}

bava_status_t bava_send_raw_write(bava_handle_t* bava_handle, uint8_t id, const uint8_t* pointer, uint8_t len)
{
    if (bava_handle == NULL)
    {
        return BAVA_STATUS_ERR_NOT_FOUND;
    }

    // Guard against transaction re-entrancy overwrite (BUG-H04)
    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    if (bava_handle->is_waiting_ack)
    {
        BAVA_CRITICAL_EXIT(bava_handle, key);
        return BAVA_STATUS_ERR_BUSY;
    }
    BAVA_CRITICAL_EXIT(bava_handle, key);

    if (BAVA_EXCEEDS_MAX_PAYLOAD(len))
    {
        return BAVA_STATUS_ERR_SIZE;
    }

    return bava_internal_send_packet(bava_handle, BAVA_WRITE, id, pointer, len, false);
}

void bava_cmd_write_ack(bava_handle_t* bava_handle, uint8_t id, bava_status_t status)
{
    uint8_t status_byte = (uint8_t)status;
    (void)bava_internal_send_packet(bava_handle, BAVA_WRITE_ACK, id, &status_byte, 1U, false);
}

void bava_cmd_read_request(bava_handle_t* bava_handle, uint8_t id)
{
    if (bava_handle == NULL)
    {
        return;
    }

    (void)bava_internal_send_packet(bava_handle, BAVA_READ_RESP, id, NULL, 0U, true);
}