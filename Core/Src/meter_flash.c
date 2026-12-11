/**
 * @file    meter_flash.c
 * @brief   Non-volatile settings persistence in STM32G030 Page 31 (0x0800F800).
 */

#include "meter_flash.h"
#include "stm32g030xx.h"
#include <stddef.h>
#include <string.h>

#define FLASH_KEY1_VAL 0x45670123UL
#define FLASH_KEY2_VAL 0xCDEF89ABUL

static void flash_unlock(void) {
  if (FLASH->CR & FLASH_CR_LOCK) {
    FLASH->KEYR = FLASH_KEY1_VAL;
    FLASH->KEYR = FLASH_KEY2_VAL;
  }
}

static void flash_lock(void) { FLASH->CR |= FLASH_CR_LOCK; }

static void flash_wait_bsy(void) {
  while (FLASH->SR & (FLASH_SR_BSY1 | FLASH_SR_CFGBSY)) {
    /* Busy wait until flash operation and configuration complete */
  }
}

static bool is_valid_settings(const settings_t *s) {
  if (!s || s->magic != METER_SETTINGS_MAGIC ||
      s->version != METER_SETTINGS_VERSION) {
    return false;
  }
  uint16_t expected_crc =
      crc16_modbus((const uint8_t *)s, sizeof(settings_t) - sizeof(uint16_t));
  if (expected_crc != s->crc) {
    return false;
  }

    if (s->k_constant < 0.0001f || s->k_constant > 99.9999f) return false;
    if (s->ec_factor < 0.001f || s->ec_factor > 99.999f) return false;
    if (s->temp_coef < 0.00f || s->temp_coef > 99.99f) return false;
    if (s->tds_coef < 0.001f || s->tds_coef > 99.999f) return false;
    if (s->slave_addr < 1 || s->slave_addr > 247) return false;
    if (s->contrast > 63) return false;
    if (s->display_unit > 2) return false;
    if (s->temp_probe_type > 2) return false;
    for (uint8_t u = 0; u < UCHAN_COUNT; u++)
    {
        const rs485_uchan_cfg_t *c = &s->uchan[u];
        if (c->factor < 0.0001f || c->factor > 99.9999f) return false;
        if (c->cal_count > 5) return false;
        if (c->reg_addr > 49999) return false;
        if (c->func_code > 1) return false;
        if (c->data_fmt > TURB_FMT_INT16) return false;
        if (c->scale > TURB_SCALE_1000) return false;
        if (c->min_range >= c->max_range) return false;
    }
    if (s->turb_slave_addr < 1 || s->turb_slave_addr > 247) return false;
    if (s->relay1_func > RELAY_FUNC_COD || s->relay2_func > RELAY_FUNC_COD) return false;
    if (s->curr1_chan > CURRENT_CHAN_COD || s->curr2_chan > CURRENT_CHAN_COD) return false;
    if (s->modbus_float_order > MODBUS_FMT_UINT32_ABCD) return false;
    if (s->cond_slave_addr < 1 || s->cond_slave_addr > 247) return false;
    if (s->sensor_count > METER_MAX_RS485_SENSORS) return false;
    for (uint8_t i = 0; i < s->sensor_count; i++)
    {
        if (s->sensor_ids[i] < 1 || s->sensor_ids[i] > 247) return false;
        if (s->sensor_types[i] > SENSOR_TYPE_COD) return false;
    }
    if (s->cond_max_range < 1.0f || s->cond_max_range > 2000000.0f) return false;
    if (s->res_max_range < 1.0f || s->res_max_range > 100000000.0f) return false;
    if (s->tds_max_range < 1.0f || s->tds_max_range > 1000000.0f) return false;
    if (s->sal_max_range < 0.1f || s->sal_max_range > 300.0f) return false;
    if (s->temp_min_range < -50.0f || s->temp_min_range > 100.0f) return false;
    if (s->temp_max_range < 0.0f || s->temp_max_range > 200.0f) return false;
    if (s->temp_min_range >= s->temp_max_range) return false;
    if (s->ec_func_code > 1 || s->ec_data_fmt > TURB_FMT_INT16) return false;
    for (uint8_t i = 0; i < 5; i++)
    {
        if (s->ec_reg_addr[i] > 49999 || s->ec_scale[i] > TURB_SCALE_1000) return false;
    }

  return true;
}

static const settings_t *select_active_page(int8_t *active_idx) {
  const settings_t *page_a = (const settings_t *)METER_FLASH_PAGE_A_ADDR;
  const settings_t *page_b = (const settings_t *)METER_FLASH_PAGE_B_ADDR;
  bool ok_a = is_valid_settings(page_a);
  bool ok_b = is_valid_settings(page_b);

  if (ok_a && ok_b) {
    if ((int32_t)(page_a->save_seq - page_b->save_seq) >= 0) {
      if (active_idx)
        *active_idx = 0;
      return page_a;
    }
    if (active_idx)
      *active_idx = 1;
    return page_b;
  }
  if (ok_a) {
    if (active_idx)
      *active_idx = 0;
    return page_a;
  }
  if (ok_b) {
    if (active_idx)
      *active_idx = 1;
    return page_b;
  }
  if (active_idx)
    *active_idx = -1;
  return NULL;
}

void meter_flash_load(settings_t *s) {
  if (!s)
    return;

  const settings_t *active = select_active_page(NULL);
  if (active) {
    memcpy(s, active, sizeof(settings_t));
    return;
  }

  /* If unprogrammed, corrupted, bad CRC, or invalid range, restore defaults */
  meter_core_default_settings(s);
  meter_flash_save(s);
}

bool meter_flash_save(const settings_t *s) {
  if (!s)
    return false;

  int8_t active_idx = -1;
  const settings_t *current = select_active_page(&active_idx);

  /* 1. Check if any setting payload actually changed (wear prevention) */
  if (current != NULL) {
    const size_t payload_off = offsetof(settings_t, k_constant);
    const size_t payload_len = offsetof(settings_t, crc) - payload_off;
    if (memcmp((const uint8_t *)current + payload_off,
               (const uint8_t *)s + payload_off, payload_len) == 0) {
      return true;
    }
  }

  settings_t new_copy;
  memcpy(&new_copy, s, sizeof(settings_t));
  new_copy.magic = METER_SETTINGS_MAGIC;
  new_copy.version = METER_SETTINGS_VERSION;
  new_copy.save_seq = (current != NULL) ? (current->save_seq + 1U) : 1U;
  new_copy.crc = crc16_modbus((const uint8_t *)&new_copy,
                              sizeof(settings_t) - sizeof(uint16_t));

  /* Write to the inactive page so power loss never destroys the previous valid
   * copy */
  uint32_t target_page =
      (active_idx == 0) ? METER_FLASH_PAGE_B_NUM : METER_FLASH_PAGE_A_NUM;
  uint32_t target_addr =
      (active_idx == 0) ? METER_FLASH_PAGE_B_ADDR : METER_FLASH_PAGE_A_ADDR;

  /* 8-byte aligned staging buffer to avoid out-of-bounds reads on odd struct
   * sizes */
  uint64_t staging[(sizeof(settings_t) + 7U) / 8U];
  memset(staging, 0xFF, sizeof(staging));
  memcpy(staging, &new_copy, sizeof(settings_t));

  /* 2. Disable interrupts during single-bank Flash erase/program */
  uint32_t primask = __get_PRIMASK();
  __disable_irq();

  flash_wait_bsy();
  flash_unlock();

  /* Clear any lingering error status flags */
  FLASH->SR = FLASH_SR_EOP | FLASH_SR_OPERR | FLASH_SR_PROGERR |
              FLASH_SR_WRPERR | FLASH_SR_PGAERR | FLASH_SR_SIZERR |
              FLASH_SR_PGSERR | FLASH_SR_MISERR | FLASH_SR_FASTERR |
              FLASH_SR_OPTVERR;

  /* 3. Page Erase */
  FLASH->CR = (FLASH->CR & ~FLASH_CR_PNB_Msk) |
              (target_page << FLASH_CR_PNB_Pos) | FLASH_CR_PER;
  FLASH->CR |= FLASH_CR_STRT;
  flash_wait_bsy();
  FLASH->CR &= ~FLASH_CR_PER;

  /* 4. Double-Word Programming (64-bit = 8-byte steps) */
  FLASH->CR |= FLASH_CR_PG;

  uint32_t dest_addr = target_addr;
  const uint32_t *src_words = (const uint32_t *)staging;
  uint32_t num_double_words = (uint32_t)(sizeof(staging) / 8U);

  for (uint32_t i = 0; i < num_double_words; i++) {
    volatile uint32_t *dest = (volatile uint32_t *)dest_addr;
    dest[0] = src_words[i * 2U + 0U];
    dest[1] = src_words[i * 2U + 1U];

    dest_addr += 8U;
    flash_wait_bsy();

    if (FLASH->SR & (FLASH_SR_PROGERR | FLASH_SR_WRPERR | FLASH_SR_PGAERR)) {
      FLASH->CR &= ~FLASH_CR_PG;
      flash_lock();
      __set_PRIMASK(primask);
      return false;
    }
  }

  FLASH->CR &= ~FLASH_CR_PG;
  flash_lock();
  __set_PRIMASK(primask);

  /* Verify written data */
  return (memcmp((const void *)target_addr, &new_copy, sizeof(settings_t)) ==
          0);
}
