#include "bava.h"
#define BAVA_CRC16_POLY 0x1021U
 
uint16_t bava_crc_update(uint16_t crc, uint8_t data) {
    crc ^= (uint16_t)((uint16_t)data << 8U);
    
    for (uint8_t i = 0U; i < 8U; i++) {
    
        if ((crc & 0x8000U) != 0U) {
            crc = (uint16_t)((uint16_t)(crc << 1U) ^ BAVA_CRC16_POLY);
        } 
        else {
            crc = (uint16_t)(crc << 1U);
        }
    }
    
    return crc;
}
