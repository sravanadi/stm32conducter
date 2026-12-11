/**
 * @file    turbidity_sensor.h
 * @brief   RS-485 Modbus RTU Master driver for Digital Conductivity (Slave 2)
 *          and Digital Turbidity (Slave 3) sensors on USART1 (PB6/PB7/PB5).
 */

#ifndef __TURBIDITY_SENSOR_H
#define __TURBIDITY_SENSOR_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Decoded live registers from Digital Conductivity Sensor (Ch 4: Reg 0..11) */
typedef struct {
    float ec_us;      /* Reg 0-1: Conductivity in uS/cm (/10) */
    float temp_c;     /* Reg 2-3: Temperature in C (/10) */
    float res_ohms;   /* Reg 4-5: Resistance in Ohms */
    float temp_ohms;  /* Reg 6-7: Temperature resistance in Ohms */
    float tds_ppm;    /* Reg 8-9: TDS in mg/L (/10) */
    float sal_ppt;    /* Reg 10-11: Salinity in PPT (/100) */
    bool  fault;      /* True if offline or timed out */
} cond_rs485_t;

/* Initialize the RS-485 Master polling engine */
void turbidity_init(void);

/* Apply Turbidity Modbus communication & decoding parameters immediately */
void turbidity_apply_config(uint8_t slave_addr, uint16_t reg_addr,
                            uint8_t func_code, uint8_t data_fmt, uint8_t scale);

/* Apply Universal EC / Multi-Param Modbus register map & decoding parameters */
void cond_rs485_apply_config(const uint16_t *regs, const uint8_t *scales,
                             uint8_t func_code, uint8_t data_fmt);

/* Configure active RS-485 sensor Slave IDs & per-slot types (AUTO / EC / TURB) */
void rs485_sensors_set_list(const uint8_t *ids, const uint8_t *types, uint8_t count);

/* Apply Universal Single-Channel RS-485 sensor config (0=TURB..5=COD) */
void uchan_apply_config(uint8_t ch, uint16_t reg_addr, uint8_t func_code,
                        uint8_t data_fmt, uint8_t scale);
float uchan_get_val(uint8_t ch);
bool uchan_is_fault(uint8_t ch);

/* Query live slot status: online (rx within 2.5s) and kind (0=UNK, 1=EC, 2..7=TURB..COD) */
void rs485_slot_status(uint8_t idx, bool *online, uint8_t *kind);

/* Periodic task: non-blocking alternating Modbus RTU polling */
void turbidity_task(uint32_t now_ms);

/* Process incoming RS-485 packet for Conductivity or Turbidity sensor */
bool turbidity_parse_packet(const uint8_t *buf, uint16_t len);

/* Turbidity getters/setters */
float turbidity_get_ntu(void);
bool turbidity_is_fault(void);
void turbidity_set_slave_addr(uint8_t addr);
uint8_t turbidity_get_slave_addr(void);
void turbidity_set_reg_addr(uint16_t reg);
uint16_t turbidity_get_reg_addr(void);

/* Digital Conductivity RS-485 getters/setters */
const cond_rs485_t *cond_rs485_get(void);
void cond_rs485_set_slave_addr(uint8_t addr);
uint8_t cond_rs485_get_slave_addr(void);

#ifdef __cplusplus
}
#endif

#endif /* __TURBIDITY_SENSOR_H */
