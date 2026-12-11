/**
 * @file    turbidity_sensor.c
 * @brief   RS-485 Modbus RTU Master driver for Digital Conductivity (Slave 2,
 *          FC03 Reg 0..11, INT32 ABCD) and Digital Turbidity (Slave 3, FC03 Reg
 *          13..14, UINT32 ABCD, /1000). 100% real RS-485 data, zero simulation.
 */

#include "turbidity_sensor.h"
#include "meter_core.h"
#include "serial_port_mointor.h"
#include "stm32g0xx_hal.h"
#include <math.h>
#include <string.h>

typedef enum {
  SLOT_UNKNOWN = 0,
  SLOT_COND = 1,
  SLOT_TURB = 2,
  SLOT_PH = 3,
  SLOT_ORP = 4,
  SLOT_RCH = 5,
  SLOT_BOD = 6,
  SLOT_COD = 7
} slot_kind_t;

typedef struct {
  uint8_t addr;
  uint8_t cfg_type;
  uint8_t kind;
  uint8_t probe_phase;
  uint32_t last_rx_ms;
} rs485_slot_t;

/* Dynamic RS-485 sensor slot table (auto-detects Conductivity vs Turbidity) */
static rs485_slot_t s_slots[METER_MAX_RS485_SENSORS];
static uint8_t s_slot_count = 0U;
static uint8_t s_poll_idx = 0U;

/* Decoded Digital Conductivity state & universal Modbus register map */
static uint8_t s_cond_addr = 2U;
static cond_rs485_t s_cond = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, true};
static uint16_t s_ec_pdu[5] = {0U, 2U, 4U, 8U, 10U};
static uint8_t s_ec_scale[5] = {TURB_SCALE_10, TURB_SCALE_10, TURB_SCALE_1,
                                TURB_SCALE_10, TURB_SCALE_100};
static uint8_t s_ec_fc = 0x03U;
static uint8_t s_ec_fmt = TURB_FMT_INT32_ABCD;
static uint8_t s_ec_reg_size = 2U;
static uint16_t s_ec_start_reg = 0U;
static uint8_t s_ec_block_count = 12U;
static bool s_ec_block_mode = true;
static uint8_t s_ec_sub_idx = 0U;
static uint8_t s_ec_last_sub_idx = 0U;

/* Universal Single-Channel RS-485 states (0=TURB, 1=PH, 2=ORP, 3=RCH, 4=BOD, 5=COD) */
typedef struct {
  uint16_t user_reg;
  uint16_t pdu_reg;
  uint8_t func_code;
  uint8_t reg_count;
  uint8_t data_fmt;
  uint8_t scale;
} uchan_link_t;

static uchan_link_t s_uchan[UCHAN_COUNT];
static float s_uchan_val[UCHAN_COUNT];
static bool s_uchan_fault[UCHAN_COUNT];
static uint8_t s_sensor_addr = 3U;

/* Shared round-robin poll cadence (250 ms per probe/read) */
static bool s_force_poll = true;
static uint32_t s_last_poll_time = 0;

static uint16_t resolve_pdu_reg(uint16_t user_reg) {
  if (user_reg >= 40001U && user_reg <= 49999U) {
    return (uint16_t)(user_reg - 40001U);
  }
  if (user_reg >= 30001U && user_reg <= 39999U) {
    return (uint16_t)(user_reg - 30001U);
  }
  return user_reg;
}

static uint32_t read_u32(const uint8_t *p, bool is_cdab) {
  if (is_cdab) {
    return ((uint32_t)p[2] << 24) | ((uint32_t)p[3] << 16) |
           ((uint32_t)p[0] << 8) | (uint32_t)p[1];
  }
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static bool decode_modbus_val(const uint8_t *p, uint8_t fmt, uint8_t scale,
                            float *out) {
  static const float k_scale_mults[4] = {1.0f, 0.1f, 0.01f, 0.001f};
  float mult =
      k_scale_mults[(scale <= TURB_SCALE_1000) ? scale : TURB_SCALE_1000];

  if (fmt == TURB_FMT_UINT16 || fmt == TURB_FMT_INT16) {
    uint16_t raw16 = ((uint16_t)p[0] << 8) | (uint16_t)p[1];
    *out = (fmt == TURB_FMT_INT16) ? ((float)((int16_t)raw16) * mult)
                                   : ((float)raw16 * mult);
    return true;
  }

  bool is_cdab = (fmt == TURB_FMT_UINT32_CDAB || fmt == TURB_FMT_INT32_CDAB ||
                  fmt == TURB_FMT_FLOAT_CDAB);
  uint32_t raw32 = read_u32(p, is_cdab);

  if (fmt == TURB_FMT_FLOAT_ABCD || fmt == TURB_FMT_FLOAT_CDAB) {
    float fval = 0.0f;
    memcpy(&fval, &raw32, sizeof(fval));
    if (isnan(fval) || isinf(fval)) {
      return false;
    }
    *out = fval;
  } else if (fmt == TURB_FMT_INT32_ABCD || fmt == TURB_FMT_INT32_CDAB) {
    *out = (float)((int32_t)raw32) * mult;
  } else {
    *out = (float)raw32 * mult;
  }
  return true;
}

static uint16_t calc_crc16(const uint8_t *buf, uint16_t len) {
  uint16_t crc = 0xFFFFU;
  for (uint16_t pos = 0; pos < len; pos++) {
    crc ^= (uint16_t)buf[pos];
    for (uint8_t i = 8; i != 0; i--) {
      if ((crc & 0x0001U) != 0U) {
        crc >>= 1;
        crc ^= 0xA001U;
      } else {
        crc >>= 1;
      }
    }
  }
  return crc;
}

static void send_modbus_read(uint8_t addr, uint8_t fc, uint16_t reg,
                             uint8_t count) {
  uint8_t query[8];
  query[0] = addr;
  query[1] = fc;
  query[2] = (uint8_t)((reg >> 8) & 0xFFU);
  query[3] = (uint8_t)(reg & 0xFFU);
  query[4] = 0x00U;
  query[5] = count;

  uint16_t crc = calc_crc16(query, 6U);
  query[6] = (uint8_t)(crc & 0xFFU);
  query[7] = (uint8_t)(crc >> 8);
  serial_monitor_send_bytes(query, 8U);
}

static void clear_cond_state(void) {
  memset(&s_cond, 0, sizeof(s_cond));
  s_cond.fault = true;
}

static void clear_uchan_state(uint8_t ch) {
  if (ch < UCHAN_COUNT) {
    s_uchan_fault[ch] = true;
    s_uchan_val[ch] = 0.0f;
  }
}

static bool has_slot_kind(uint8_t kind) {
  for (uint8_t i = 0; i < s_slot_count; i++) {
    if (s_slots[i].kind == kind && s_slots[i].last_rx_ms != 0U) {
      return true;
    }
  }
  return false;
}

void turbidity_init(void) {
  memset(s_slots, 0, sizeof(s_slots));
  s_slots[0].addr = 2U;
  s_slots[1].addr = 3U;
  s_slot_count = 2U;
  s_poll_idx = 0U;

  s_cond_addr = 2U;
  clear_cond_state();

  s_sensor_addr = 3U;
  for (uint8_t ch = 0; ch < UCHAN_COUNT; ch++) {
    s_uchan[ch].user_reg = (ch == UCHAN_TURB) ? 13U : 0U;
    s_uchan[ch].pdu_reg = s_uchan[ch].user_reg;
    s_uchan[ch].func_code = 0x03U;
    s_uchan[ch].reg_count = (ch == UCHAN_PH || ch == UCHAN_ORP || ch == UCHAN_RCH) ? 1U : 2U;
    s_uchan[ch].data_fmt = TURB_FMT_UINT32_ABCD;
    s_uchan[ch].scale = (ch == UCHAN_TURB) ? TURB_SCALE_1000 : TURB_SCALE_1;
    clear_uchan_state(ch);
  }

  s_force_poll = true;
  s_last_poll_time = 0;
}

void rs485_sensors_set_list(const uint8_t *ids, const uint8_t *types, uint8_t count) {
  rs485_slot_t next[METER_MAX_RS485_SENSORS];
  uint8_t next_count = 0U;

  memset(next, 0, sizeof(next));
  if (ids != NULL) {
    if (count > METER_MAX_RS485_SENSORS) {
      count = METER_MAX_RS485_SENSORS;
    }
    for (uint8_t i = 0; i < count; i++) {
      uint8_t id = ids[i];
      if (id < 1U || id > 247U) {
        continue;
      }
      /* Skip duplicates */
      bool dup = false;
      for (uint8_t d = 0; d < next_count; d++) {
        if (next[d].addr == id) {
          dup = true;
          break;
        }
      }
      if (dup) {
        continue;
      }

      uint8_t cfg = (types != NULL && types[i] <= SENSOR_TYPE_COD)
                        ? types[i]
                        : SENSOR_TYPE_AUTO;

      next[next_count].addr = id;
      next[next_count].cfg_type = cfg;
      for (uint8_t j = 0; j < s_slot_count; j++) {
        if (s_slots[j].addr == id && s_slots[j].cfg_type == cfg) {
          next[next_count] = s_slots[j];
          break;
        }
      }
      if (cfg != SENSOR_TYPE_AUTO) {
        next[next_count].kind = cfg;
      }
      next_count++;
    }
  }

  memcpy(s_slots, next, sizeof(s_slots));
  s_slot_count = next_count;
  if (s_poll_idx >= s_slot_count) {
    s_poll_idx = 0U;
  }

  if (!has_slot_kind(SLOT_COND)) {
    clear_cond_state();
  }
  for (uint8_t ch = 0; ch < UCHAN_COUNT; ch++) {
    if (!has_slot_kind((uint8_t)(SLOT_TURB + ch))) {
      clear_uchan_state(ch);
    }
  }
  s_force_poll = true;
}

void cond_rs485_apply_config(const uint16_t *regs, const uint8_t *scales,
                             uint8_t func_code, uint8_t data_fmt) {
  uint8_t new_fc = (func_code == 1U) ? 0x04U : 0x03U;
  uint8_t new_fmt =
      (data_fmt <= TURB_FMT_INT16) ? data_fmt : TURB_FMT_INT32_ABCD;
  uint8_t reg_sz =
      (new_fmt == TURB_FMT_UINT16 || new_fmt == TURB_FMT_INT16) ? 1U : 2U;

  uint16_t min_r = 0xFFFFU;
  uint16_t max_end = 0U;
  for (uint8_t i = 0; i < 5U; i++) {
    s_ec_pdu[i] = resolve_pdu_reg(regs ? regs[i] : (uint16_t)(i * 2U));
    s_ec_scale[i] =
        (scales && scales[i] <= TURB_SCALE_1000) ? scales[i] : TURB_SCALE_1;
    if (s_ec_pdu[i] < min_r) {
      min_r = s_ec_pdu[i];
    }
    if ((uint16_t)(s_ec_pdu[i] + reg_sz) > max_end) {
      max_end = (uint16_t)(s_ec_pdu[i] + reg_sz);
    }
  }

  s_ec_fc = new_fc;
  s_ec_fmt = new_fmt;
  s_ec_reg_size = reg_sz;
  s_ec_start_reg = min_r;
  uint16_t span = (max_end > min_r) ? (uint16_t)(max_end - min_r) : reg_sz;
  s_ec_block_mode = (span <= 16U);
  s_ec_block_count = s_ec_block_mode ? (uint8_t)span : reg_sz;
  s_ec_sub_idx = 0U;
  s_force_poll = true;
}

void rs485_slot_status(uint8_t idx, bool *online, uint8_t *kind) {
  if (idx >= s_slot_count) {
    if (online) *online = false;
    if (kind) *kind = 0U;
    return;
  }
  if (online) *online = (s_slots[idx].last_rx_ms != 0U);
  if (kind) *kind = s_slots[idx].kind;
}

void uchan_apply_config(uint8_t ch, uint16_t reg_addr, uint8_t func_code,
                        uint8_t data_fmt, uint8_t scale) {
  if (ch >= UCHAN_COUNT) {
    return;
  }
  uint16_t new_pdu = resolve_pdu_reg(reg_addr);
  uint8_t new_fc = (func_code == 1U) ? 0x04U : 0x03U;
  uint8_t new_fmt =
      (data_fmt <= TURB_FMT_INT16) ? data_fmt : TURB_FMT_UINT32_ABCD;
  uint8_t new_scale = (scale <= TURB_SCALE_1000) ? scale : TURB_SCALE_1000;
  uint8_t new_count =
      (new_fmt == TURB_FMT_UINT16 || new_fmt == TURB_FMT_INT16) ? 1U : 2U;

  uchan_link_t *uc = &s_uchan[ch];
  bool link_changed = (new_pdu != uc->pdu_reg) || (new_fc != uc->func_code) ||
                      (new_count != uc->reg_count);

  uc->user_reg = reg_addr;
  uc->pdu_reg = new_pdu;
  uc->func_code = new_fc;
  uc->data_fmt = new_fmt;
  uc->scale = new_scale;
  uc->reg_count = new_count;
  s_force_poll = true;

  if (link_changed) {
    clear_uchan_state(ch);
    uint8_t target_kind = (uint8_t)(SLOT_TURB + ch);
    for (uint8_t i = 0; i < s_slot_count; i++) {
      if (s_slots[i].kind == target_kind) {
        s_slots[i].last_rx_ms = 0U;
        if (s_slots[i].cfg_type == SENSOR_TYPE_AUTO) {
          s_slots[i].kind = SLOT_UNKNOWN;
          s_slots[i].probe_phase = 1U;
        }
      }
    }
  }
}

float uchan_get_val(uint8_t ch) {
  return (ch < UCHAN_COUNT) ? s_uchan_val[ch] : 0.0f;
}

bool uchan_is_fault(uint8_t ch) {
  return (ch < UCHAN_COUNT) ? s_uchan_fault[ch] : true;
}

void turbidity_apply_config(uint8_t slave_addr, uint16_t reg_addr,
                            uint8_t func_code, uint8_t data_fmt,
                            uint8_t scale) {
  s_sensor_addr = (slave_addr >= 1U && slave_addr <= 247U) ? slave_addr : 3U;
  uchan_apply_config(UCHAN_TURB, reg_addr, func_code, data_fmt, scale);
}

void turbidity_set_slave_addr(uint8_t addr) {
  s_sensor_addr = (addr >= 1U && addr <= 247U) ? addr : 3U;
}

uint8_t turbidity_get_slave_addr(void) {
  for (uint8_t i = 0; i < s_slot_count; i++) {
    if (s_slots[i].kind == SLOT_TURB) {
      return s_slots[i].addr;
    }
  }
  return s_sensor_addr;
}

void turbidity_set_reg_addr(uint16_t reg) {
  uint8_t fc_idx = (s_uchan[UCHAN_TURB].func_code == 0x04U) ? 1U : 0U;
  uchan_apply_config(UCHAN_TURB, reg, fc_idx, s_uchan[UCHAN_TURB].data_fmt,
                     s_uchan[UCHAN_TURB].scale);
}

uint16_t turbidity_get_reg_addr(void) { return s_uchan[UCHAN_TURB].user_reg; }
float turbidity_get_ntu(void) { return s_uchan_val[UCHAN_TURB]; }
bool turbidity_is_fault(void) { return s_uchan_fault[UCHAN_TURB]; }

const cond_rs485_t *cond_rs485_get(void) { return &s_cond; }

void cond_rs485_set_slave_addr(uint8_t addr) {
  if (addr >= 1U && addr <= 247U) {
    s_cond_addr = addr;
  }
}

uint8_t cond_rs485_get_slave_addr(void) {
  for (uint8_t i = 0; i < s_slot_count; i++) {
    if (s_slots[i].kind == SLOT_COND) {
      return s_slots[i].addr;
    }
  }
  return s_cond_addr;
}

void turbidity_task(uint32_t now_ms) {
  /* Timeout checks: clear stale values & re-enable auto-detect if offline >
   * 2500 ms */
  for (uint8_t i = 0; i < s_slot_count; i++) {
    if (s_slots[i].last_rx_ms != 0U &&
        (now_ms - s_slots[i].last_rx_ms) > 2500U) {
      uint8_t old_kind = s_slots[i].kind;
      s_slots[i].last_rx_ms = 0U;
      if (s_slots[i].cfg_type == SENSOR_TYPE_AUTO) {
        s_slots[i].kind = SLOT_UNKNOWN;
      }
      if (old_kind == SLOT_COND && !has_slot_kind(SLOT_COND)) {
        clear_cond_state();
      } else if (old_kind >= SLOT_TURB &&
                 old_kind < (uint8_t)(SLOT_TURB + UCHAN_COUNT) &&
                 !has_slot_kind(old_kind)) {
        clear_uchan_state((uint8_t)(old_kind - SLOT_TURB));
      }
    }
  }

  if (s_slot_count == 0U) {
    return;
  }

  /* Round-robin poll across configured RS-485 sensor slots every 250 ms */
  if (s_force_poll || (now_ms - s_last_poll_time) >= 250U) {
    s_force_poll = false;
    s_last_poll_time = now_ms;

    if (s_poll_idx >= s_slot_count) {
      s_poll_idx = 0U;
    }
    rs485_slot_t *slot = &s_slots[s_poll_idx];

    if (slot->kind == SLOT_COND) {
      if (s_ec_block_mode) {
        send_modbus_read(slot->addr, s_ec_fc, s_ec_start_reg, s_ec_block_count);
      } else {
        s_ec_last_sub_idx = s_ec_sub_idx;
        send_modbus_read(slot->addr, s_ec_fc, s_ec_pdu[s_ec_sub_idx],
                         s_ec_reg_size);
        s_ec_sub_idx = (uint8_t)((s_ec_sub_idx + 1U) % 5U);
      }
    } else if (slot->kind >= SLOT_TURB &&
               slot->kind < (uint8_t)(SLOT_TURB + UCHAN_COUNT)) {
      uint8_t ch = (uint8_t)(slot->kind - SLOT_TURB);
      send_modbus_read(slot->addr, s_uchan[ch].func_code, s_uchan[ch].pdu_reg,
                       s_uchan[ch].reg_count);
    } else {
      /* Auto-detect: alternate EC and Turbidity query */
      if (slot->probe_phase == 0U) {
        send_modbus_read(slot->addr, s_ec_fc, s_ec_start_reg, s_ec_block_count);
        slot->probe_phase = 1U;
      } else {
        send_modbus_read(slot->addr, s_uchan[UCHAN_TURB].func_code,
                         s_uchan[UCHAN_TURB].pdu_reg,
                         s_uchan[UCHAN_TURB].reg_count);
        slot->probe_phase = 0U;
      }
    }

    s_poll_idx = (uint8_t)((s_poll_idx + 1U) % s_slot_count);
  }
}

bool turbidity_parse_packet(const uint8_t *buf, uint16_t len) {
  if (!buf || len < 5U) {
    return false;
  }

  int8_t slot_idx = -1;
  for (uint8_t i = 0; i < s_slot_count; i++) {
    if (s_slots[i].addr == buf[0]) {
      slot_idx = (int8_t)i;
      break;
    }
  }
  if (slot_idx < 0) {
    return false;
  }

  uint8_t byte_count = buf[2];
  if (len < (uint16_t)(byte_count + 5U)) {
    return false;
  }

  uint8_t cfg_type = s_slots[slot_idx].cfg_type;
  uint8_t ec_exp_bytes =
      s_ec_block_mode ? (uint8_t)(s_ec_block_count * 2U)
                      : (uint8_t)(s_ec_reg_size * 2U);
  bool is_cond = (cfg_type == SENSOR_TYPE_AUTO || cfg_type == SENSOR_TYPE_EC) &&
                 (buf[1] == s_ec_fc && byte_count == ec_exp_bytes);

  int8_t uch_match = -1;
  if (!is_cond) {
    if (cfg_type >= SENSOR_TYPE_TURB && cfg_type <= SENSOR_TYPE_COD) {
      uint8_t ch = (uint8_t)(cfg_type - SENSOR_TYPE_TURB);
      if (buf[1] == s_uchan[ch].func_code &&
          byte_count == (uint8_t)(s_uchan[ch].reg_count * 2U)) {
        uch_match = (int8_t)ch;
      }
    } else if (cfg_type == SENSOR_TYPE_AUTO) {
      if (buf[1] == s_uchan[UCHAN_TURB].func_code &&
          byte_count == (uint8_t)(s_uchan[UCHAN_TURB].reg_count * 2U)) {
        uch_match = UCHAN_TURB;
      }
    }
  }

  if (!is_cond && uch_match < 0) {
    return false;
  }

  uint16_t rx_crc =
      (uint16_t)buf[byte_count + 3U] | ((uint16_t)buf[byte_count + 4U] << 8);
  if (calc_crc16(buf, (uint16_t)(byte_count + 3U)) != rx_crc) {
    return false;
  }

  s_slots[slot_idx].last_rx_ms = HAL_GetTick();

  if (is_cond) {
    s_slots[slot_idx].kind = SLOT_COND;
    s_cond_addr = s_slots[slot_idx].addr;

    float *const dst[5] = {&s_cond.ec_us, &s_cond.temp_c, &s_cond.res_ohms,
                           &s_cond.tds_ppm, &s_cond.sal_ppt};
    if (s_ec_block_mode) {
      for (uint8_t i = 0; i < 5U; i++) {
        float v = 0.0f;
        uint16_t off = (uint16_t)((s_ec_pdu[i] - s_ec_start_reg) * 2U);
        if (decode_modbus_val(&buf[3U + off], s_ec_fmt, s_ec_scale[i], &v)) {
          *dst[i] = (i != 1U && v < 0.0f) ? 0.0f : v;
        }
      }
    } else {
      float v = 0.0f;
      uint8_t ch = s_ec_last_sub_idx;
      if (ch < 5U && decode_modbus_val(&buf[3], s_ec_fmt, s_ec_scale[ch], &v)) {
        *dst[ch] = (ch != 1U && v < 0.0f) ? 0.0f : v;
      }
    }
    s_cond.fault = false;
    return true;
  }

  uint8_t ch = (uint8_t)uch_match;
  s_slots[slot_idx].kind = (uint8_t)(SLOT_TURB + ch);
  if (ch == UCHAN_TURB) {
    s_sensor_addr = s_slots[slot_idx].addr;
  }

  float val = 0.0f;
  if (!decode_modbus_val(&buf[3], s_uchan[ch].data_fmt, s_uchan[ch].scale,
                         &val)) {
    return false;
  }

  if (ch != UCHAN_ORP && val < 0.0f) {
    val = 0.0f;
  }
  if (val > 10000.0f) {
    val = 10000.0f;
  }
  if (ch == UCHAN_ORP && val < -10000.0f) {
    val = -10000.0f;
  }

  s_uchan_val[ch] = val;
  s_uchan_fault[ch] = false;
  return true;
}
