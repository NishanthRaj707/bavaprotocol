#include "bava.h"
#include <string.h>


// Initialization function
void bava_init(bava_handle_t* bava_handle, bava_tx_cb_t bava_tx_callback)
{
    if (bava_handle == NULL)
    {
        return;
    }

    memset(bava_handle, 0, sizeof(bava_handle_t));
    bava_handle->tx_callback = bava_tx_callback;
    bava_handle->rx_state = BAVA_STATE_WAIT_OVERHEAD;

#ifdef ESP_PLATFORM
    bava_handle->tx_mutex = xSemaphoreCreateMutexStatic(&bava_handle->tx_mutex_buffer);
    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    bava_handle->rx_mux = mux;
#elif defined(__ZEPHYR__)
    k_mutex_init(&bava_handle->tx_mutex);
    k_spinlock_init(&bava_handle->rx_lock);
#else
    bava_handle->tx_lock = false;
#endif
}


// Registering the variables with strict validation and access permissions
bool bava_register_var(bava_handle_t* bava_handle, uint8_t id, void* variable_pointer, uint8_t variable_size, uint8_t permissions)
{
    // Hard guard clauses
    if (bava_handle == NULL || variable_pointer == NULL)
    {
        return false;
    }

    if (variable_size == 0U || BAVA_EXCEEDS_MAX_PAYLOAD(variable_size))
    {
        return false;
    }

    uint8_t access_perm = (uint8_t)(permissions & BAVA_PERM_MASK);
    uint8_t type_perm   = (uint8_t)(permissions & BAVA_TYPE_MASK);
    if ((access_perm != BAVA_PERM_READ_ONLY && access_perm != BAVA_PERM_READ_WRITE) ||
        (type_perm != BAVA_TYPE_RAW && type_perm != BAVA_TYPE_U16 && type_perm != BAVA_TYPE_U32))
    {
        return false;
    }

    bool registered = false;
    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);

    if (bava_handle->var_count < BAVA_MAX_VARIABLES)
    {
        bool duplicate = false;
        for (uint8_t i = 0; i < bava_handle->var_count; i++)
        {
            if (bava_handle->variables[i].id == id)
            {
                duplicate = true;
                break;
            }
        }

        if (!duplicate)
        {
            uint8_t index = bava_handle->var_count;
            bava_handle->variables[index].id = id;
            bava_handle->variables[index].var_ptr = variable_pointer;
            bava_handle->variables[index].size = variable_size;
            bava_handle->variables[index].permissions = permissions;
            bava_handle->variables[index].updated = false;

            bava_handle->var_count++;
            registered = true;
        }
    }

    BAVA_CRITICAL_EXIT(bava_handle, key);

    return registered;
}

// User-facing API to set the error/status callback
void bava_set_error_callback(bava_handle_t* bava_handle, bava_error_cb_t error_callback)
{
    if (bava_handle != NULL)
    {
        bava_handle->error_callback = error_callback;
    }
}

// Check the updated status
bool bava_var_updated(bava_handle_t* bava_handle, uint8_t id)
{
    if (bava_handle == NULL)
    {
        return false;
    }

    bool updated = false;
    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    for (uint8_t i = 0; i < bava_handle->var_count; i++)
    {
        if (bava_handle->variables[i].id == id)
        {
            updated = bava_handle->variables[i].updated;
            break;
        }
    }
    BAVA_CRITICAL_EXIT(bava_handle, key);
    return updated;
}

// Clear the update status
void bava_var_clear_update_status(bava_handle_t* bava_handle, uint8_t id)
{
    if (bava_handle == NULL)
    {
        return;
    }

    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    for (uint8_t i = 0; i < bava_handle->var_count; i++)
    {
        if (bava_handle->variables[i].id == id)
        {
            bava_handle->variables[i].updated = false;
            break;
        }
    }
    BAVA_CRITICAL_EXIT(bava_handle, key);
}

// Thread-safe / ISR-safe read of dictionary variable to prevent data tearing
bool bava_read_var(bava_handle_t *bava, uint8_t id, void *dest_buf, uint8_t size)
{
    if (bava == NULL || dest_buf == NULL || size == 0U)
    {
        return false;
    }

    for (uint8_t i = 0; i < bava->var_count; i++)
    {
        if (bava->variables[i].id == id)
        {
            if (bava->variables[i].size != size || bava->variables[i].var_ptr == NULL)
            {
                return false;
            }

            bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava);
            memcpy(dest_buf, bava->variables[i].var_ptr, (size_t)size);
            BAVA_CRITICAL_EXIT(bava,key);

            return true;
        }
    }

    return false;
}

// Internal update function
bava_status_t bava_internal_update(bava_handle_t* bava_handle, uint8_t id, const uint8_t* payload, uint8_t size)
{
    if (bava_handle == NULL || (payload == NULL && size > 0U))
    {
        return BAVA_STATUS_ERR_NOT_FOUND;
    }

    for (uint8_t i = 0; i < bava_handle->var_count; i++)
    {
        if (bava_handle->variables[i].id == id)
        {
            // 1. Permission Check: fail-closed lower-nibble check preserves Gate 5 across all type flags
            if ((bava_handle->variables[i].permissions & BAVA_PERM_MASK) != BAVA_PERM_READ_WRITE)
            {
                return BAVA_STATUS_ERR_RO;
            }

            // 2. Size Check: reject payload size mismatch
            if (bava_handle->variables[i].size != size)
            {
                return BAVA_STATUS_ERR_SIZE;
            }

            if (bava_handle->variables[i].var_ptr == NULL)
            {
                return BAVA_STATUS_ERR_NOT_FOUND;
            }

            // 3. Stage endianness conversion outside critical section, then commit atomically under lock
            uint16_t temp_u16;
            uint32_t temp_u32;
            const void* src_ptr = payload;
            uint8_t type_flag = (uint8_t)(bava_handle->variables[i].permissions & BAVA_TYPE_MASK);

            if (type_flag == BAVA_TYPE_U16 && size == 2U)
            {
                memcpy(&temp_u16, payload, sizeof(temp_u16));
                temp_u16 = bava_ntohs(temp_u16);
                src_ptr = &temp_u16;
            }
            else if (type_flag == BAVA_TYPE_U32 && size == 4U)
            {
                memcpy(&temp_u32, payload, sizeof(temp_u32));
                temp_u32 = bava_ntohl(temp_u32);
                src_ptr = &temp_u32;
            }

            bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
            memcpy(bava_handle->variables[i].var_ptr, src_ptr, (size_t)size);
            bava_handle->variables[i].updated = true;
            BAVA_CRITICAL_EXIT(bava_handle, key);

            return BAVA_STATUS_OK;
        }
    }

    return BAVA_STATUS_ERR_NOT_FOUND;
}

void bava_get_stats(const bava_handle_t* bava_handle, bava_gate_stats_t* out_stats)
{
    if (bava_handle == NULL || out_stats == NULL)
    {
        return;
    }

    bava_handle_t* lock_handle = (bava_handle_t*)bava_handle;
    bava_crit_key_t key = BAVA_CRITICAL_ENTER(lock_handle);
    memcpy(out_stats, &bava_handle->stats, sizeof(bava_gate_stats_t));
    BAVA_CRITICAL_EXIT(lock_handle, key);
}

void bava_reset_stats(bava_handle_t* bava_handle)
{
    if (bava_handle == NULL)
    {
        return;
    }

    bava_crit_key_t key = BAVA_CRITICAL_ENTER(bava_handle);
    memset(&bava_handle->stats, 0, sizeof(bava_gate_stats_t));
    BAVA_CRITICAL_EXIT(bava_handle,key);
}
