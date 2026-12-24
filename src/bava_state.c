#include "bava.h"

extern bava_status_t bava_internal_update(bava_handle_t* bava_handle, uint8_t id, const uint8_t* payload, uint8_t size);
extern uint16_t bava_crc_update(uint16_t crc, uint8_t data);

/* Must be called while holding BAVA_CRITICAL_ENTER(bava_handle) */
static inline void bava_rx_reset_to_overhead(bava_handle_t* bava_handle)
{
    bava_handle->rx_state = BAVA_STATE_WAIT_OVERHEAD;
    bava_handle->is_cobs_distance_255 = false;
    bava_handle->start_time = bava_handle->current_time_ms;
}

void bava_process_byte(bava_handle_t* bava_handle, uint8_t rx_byte)
{
    if (bava_handle == NULL)
    {
        return;
    }

    if (rx_byte == 0x00)
    {
        bool invoke_error_cb = false;
        bava_status_t cb_status = BAVA_STATUS_OK;
        bool update_read_resp = false;
        bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
        bava_rx_state_t state_snapshot = bava_handle->rx_state;

        if (state_snapshot == BAVA_STATE_VERIFY_DELIMITER)
        {
            if (bava_handle->cobs_distance != 1U)
            {
                
                bava_handle->stats.gate2_cobs++;
                bava_rx_reset_to_overhead(bava_handle);
                BAVA_CRITICAL_EXIT(bava_handle, key);
                return;
            }

            if (bava_handle->incoming_crc == bava_handle->current_crc)
            {
                if (bava_handle->rx_cmd == BAVA_WRITE)
                {
                    BAVA_CRITICAL_EXIT(bava_handle, key);
                    bava_status_t status = bava_internal_update(bava_handle, bava_handle->rx_id, bava_handle->rx_payload, bava_handle->rx_len);
                    key = BAVA_CRITICAL_ENTER(bava_handle);
                    if (status == BAVA_STATUS_OK) {
                        bava_handle->stats.rx_committed_ok++;
                    } else if (status == BAVA_STATUS_ERR_RO) {
                        bava_handle->stats.gate5_ro++;
                    } else if (status == BAVA_STATUS_ERR_SIZE) {
                        bava_handle->stats.gate5_size++;
                    } else if (status == BAVA_STATUS_ERR_NOT_FOUND) {
                        bava_handle->stats.gate5_not_found++;
                    }
                    bava_handle->pending_ack_id = bava_handle->rx_id;
                    bava_handle->pending_ack_status = status;
                    bava_handle->pending_ack_tx = true;
                    bava_rx_reset_to_overhead(bava_handle);
                    BAVA_CRITICAL_EXIT(bava_handle, key);
                    return;
                }
                else if (bava_handle->rx_cmd == BAVA_READ)
                {
                    bava_handle->pending_read_resp_id = bava_handle->rx_id;
                    bava_handle->pending_read_resp_tx = true;
                    bava_rx_reset_to_overhead(bava_handle);
                    BAVA_CRITICAL_EXIT(bava_handle, key);
                    return;
                }
                else if (bava_handle->rx_cmd == BAVA_WRITE_ACK || bava_handle->rx_cmd == BAVA_READ_RESP)
                {
                    bool matched = false;
                    if (bava_handle->is_waiting_ack && bava_handle->waiting_ack_id == bava_handle->rx_id && (bava_handle->waiting_ack_cmd | 0x80U) == bava_handle->rx_cmd)
                    {
                        bava_handle->is_waiting_ack = false;
                        matched = true;
                    }

                    if (!matched)
                    {
                        bava_rx_reset_to_overhead(bava_handle);
                        BAVA_CRITICAL_EXIT(bava_handle, key);
                        return;
                    }

                    if (bava_handle->rx_cmd == BAVA_WRITE_ACK)
                    {
                        if (bava_handle->rx_len >= 1U)
                        {
                            bava_status_t ack_status = (bava_status_t)bava_handle->rx_payload[0];
                            if (ack_status == BAVA_STATUS_OK)
                            {
                                bava_handle->stats.ack_ok_received++;
                            }
                            else
                            {
                                invoke_error_cb = true;
                                cb_status = ack_status;
                            }
                        }
                        else
                        {
                            invoke_error_cb = true;
                            cb_status = BAVA_ERR_INVALID_PAYLOAD_LENGTH;
                        }
                    }
                    else
                    {
                        if (bava_handle->rx_len == 0U)
                        {
                            invoke_error_cb = true;
                            cb_status = BAVA_STATUS_ERR_NOT_FOUND;
                        }
                        else
                        {
                            update_read_resp = true;
                        }
                    }

                    bava_rx_reset_to_overhead(bava_handle);
                    BAVA_CRITICAL_EXIT(bava_handle, key);
                    
                    if (update_read_resp)
                    {
                        bava_status_t status = bava_internal_update(bava_handle, bava_handle->rx_id, bava_handle->rx_payload, bava_handle->rx_len);
                        if (status != BAVA_STATUS_OK)
                        {
                            bava_crit_key_t stat_key = BAVA_CRITICAL_ENTER(bava_handle);
                            if (status == BAVA_STATUS_ERR_RO) {
                                bava_handle->stats.gate5_ro++;
                            } else if (status == BAVA_STATUS_ERR_SIZE) {
                                bava_handle->stats.gate5_size++;
                            } else if (status == BAVA_STATUS_ERR_NOT_FOUND) {
                                bava_handle->stats.gate5_not_found++;
                            }
                            BAVA_CRITICAL_EXIT(bava_handle, stat_key);

                            invoke_error_cb = true;
                            cb_status = status;
                        }
                    }
                    
                    if (invoke_error_cb && (bava_handle->error_callback != NULL))
                    {
                        bava_handle->error_callback(bava_handle->rx_id, cb_status);
                    }
                    return;
                }
                else
                {
                    bava_rx_reset_to_overhead(bava_handle);
                    BAVA_CRITICAL_EXIT(bava_handle, key);
                    return;
                }
            }
            else
            {
                bava_handle->stats.gate4_crc++;
                bava_rx_reset_to_overhead(bava_handle);
                BAVA_CRITICAL_EXIT(bava_handle, key);
                return;
            }
        }

        if (state_snapshot != BAVA_STATE_VERIFY_DELIMITER &&
            state_snapshot != BAVA_STATE_WAIT_OVERHEAD &&
            state_snapshot != BAVA_STATE_WAIT_ZERO)
        {
            bava_handle->stats.gate1_frame_bound++;
        }
        bava_rx_reset_to_overhead(bava_handle);
        BAVA_CRITICAL_EXIT(bava_handle, key);
        return;
    }

    if (bava_handle->rx_state == BAVA_STATE_WAIT_OVERHEAD)
    {
        bava_handle->cobs_distance = rx_byte;
        bava_handle->is_cobs_distance_255 = (rx_byte == 0xFFU);
        bava_handle->current_crc = 0xFFFFU;
        bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
        bava_handle->start_time = bava_handle->current_time_ms;
        bava_handle->rx_state = BAVA_STATE_READ_CMD;
        BAVA_CRITICAL_EXIT(bava_handle, key);
        return;
    }

    if (bava_handle->rx_state == BAVA_STATE_WAIT_ZERO)
    {
        return;
    }

    bava_handle->cobs_distance--;
    uint8_t byte;

    if (bava_handle->cobs_distance == 0)
    {
        bool skip_zero = bava_handle->is_cobs_distance_255;
        bava_handle->cobs_distance = rx_byte;
        bava_handle->is_cobs_distance_255 =(rx_byte == 0xFF);

        if(skip_zero){
            return;
        }

        byte = 0x00;
    }
    else
    {
        byte = rx_byte;
    }

    // 5. Finite State Machine parsing pure data bytes
    switch (bava_handle->rx_state)
    {
        case BAVA_STATE_READ_CMD:
             bava_handle->rx_cmd = byte;
             if (byte == BAVA_READ || byte == BAVA_WRITE || byte == BAVA_READ_RESP || byte == BAVA_WRITE_ACK) {
                 bava_handle->current_crc = bava_crc_update(bava_handle->current_crc, byte);
                 bava_handle->rx_state = BAVA_STATE_READ_ID;
             } else {
                 // Fail-fast mismatch: instantly reject invalid commands
                 bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
                 bava_handle->stats.gate3_header++;
                 bava_handle->rx_state = BAVA_STATE_WAIT_ZERO;
                 BAVA_CRITICAL_EXIT(bava_handle, key);
             }
             break;

        case BAVA_STATE_READ_ID:
             bava_handle->rx_id = byte;
             bava_handle->rx_state = BAVA_STATE_READ_LEN;
             bava_handle->current_crc = bava_crc_update(bava_handle->current_crc, byte);
             break;

        case BAVA_STATE_READ_LEN:
             bava_handle->rx_len = byte;
             bava_handle->rx_idx = 0;
             bava_handle->current_crc = bava_crc_update(bava_handle->current_crc, byte);

             if (BAVA_EXCEEDS_MAX_PAYLOAD(bava_handle->rx_len)) {
                bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
                bava_handle->stats.gate3_header++;
                bava_handle->rx_state = BAVA_STATE_WAIT_ZERO;
                BAVA_CRITICAL_EXIT(bava_handle, key);
                if (bava_handle->error_callback != NULL) {
                    bava_handle->error_callback(bava_handle->rx_id, BAVA_ERR_INVALID_PAYLOAD_LENGTH);
                }
             } else if (bava_handle->rx_len == 0) {
                bava_handle->rx_state = BAVA_STATE_READ_CRC1;
             } else {
                bava_handle->rx_state = BAVA_STATE_READ_PAYLOAD;
             }
             break;
        
        case BAVA_STATE_READ_PAYLOAD:
             bava_handle->rx_payload[bava_handle->rx_idx] = byte;
             bava_handle->rx_idx++;
             bava_handle->current_crc = bava_crc_update(bava_handle->current_crc, byte);

             if (bava_handle->rx_idx >= bava_handle->rx_len) {
                bava_handle->rx_state = BAVA_STATE_READ_CRC1;
             }
             break;

        case BAVA_STATE_READ_CRC1:
             bava_handle->incoming_crc = (uint16_t)byte;
             bava_handle->rx_state = BAVA_STATE_READ_CRC2;
             break;
        
        case BAVA_STATE_READ_CRC2:
             bava_handle->incoming_crc |= (uint16_t)((uint16_t)byte << 8U);
             bava_handle->rx_state = BAVA_STATE_VERIFY_DELIMITER;
             break;

        case BAVA_STATE_VERIFY_DELIMITER:
        {
             bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
             bava_handle->stats.gate1_frame_bound++;
             bava_handle->rx_state = BAVA_STATE_WAIT_ZERO;
             BAVA_CRITICAL_EXIT(bava_handle, key);
             break;
        }
        default:
             /* BAVA_STATE_WAIT_ZERO and BAVA_STATE_WAIT_OVERHEAD return before switch */
             break;
    }
}
