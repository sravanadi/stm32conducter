/**
 * @file    meter_core.c
 * @brief   Core calculation engine, data models, calibration, and Modbus RTU
 *          for Mirrant TDS 4002 Conductivity/TDS/Resistivity/Salinity meter.
 */

#include "meter_core.h"
#include "turbidity_sensor.h"
#include <math.h>
#include <string.h>

#define NTC_R25 10000.0f
#define NTC_T25 298.15f
#define NTC_BETA 3950.0f

void meter_core_default_settings(settings_t *s) {
  if (!s)
    return;
  memset(s, 0, sizeof(settings_t));

  s->magic = METER_SETTINGS_MAGIC;
  s->version = METER_SETTINGS_VERSION;
  s->save_seq = 1;

  /* 1. Probe Settings (Manual Ch 4 defaults: Constant=1.00, TempCoef=2.00%) */
  s->k_constant = 1.0000f;
  s->ec_offset = 0.0f;
  s->ec_factor = 1.000f;
  s->cal_points_count = 0;
  s->temp_coef = 2.00f; /* 2.00 %/C */
  s->tds_coef = 0.500f; /* 0.500 ppm per uS/cm */
  s->display_unit = UNIT_AUTO;

  /* 2. Temperature Settings */
  s->temp_probe_type = TEMP_PROBE_PT1000;
  s->temp_unit = TEMP_UNIT_C;
  s->temp_cal_offset = 0.0f;
  s->manual_temp = 25.0f;

  /* 3. Alarm / Relay Settings */
  s->relay1_func = RELAY_FUNC_COND;
  s->relay1_on_val = 2000.0f;  /* High alarm ON at 2000 */
  s->relay1_off_val = 1800.0f; /* High alarm OFF at 1800 */
  s->relay1_wash_int_min = 60;
  s->relay1_wash_time_s = 10;
  s->relay1_wash_state = WASH_STATE_HOLD;

  s->relay2_func = RELAY_FUNC_COND;
  s->relay2_on_val = 100.0f;  /* Low alarm ON at 100 */
  s->relay2_off_val = 120.0f; /* Low alarm OFF at 120 */
  s->relay2_wash_int_min = 60;
  s->relay2_wash_time_s = 10;
  s->relay2_wash_state = WASH_STATE_HOLD;

  /* 4. Current Output Settings */
  s->curr1_type = CURRENT_4_20MA;
  s->curr1_chan = CURRENT_CHAN_COND;
  s->curr1_min_val = 0.0f;
  s->curr1_max_val = 2000.0f;

  s->curr2_type = CURRENT_4_20MA;
  s->curr2_chan = CURRENT_CHAN_TEMP;
  s->curr2_min_val = 0.0f;
  s->curr2_max_val = 100.0f;

  /* 5. Communication Settings */
  s->slave_addr = 1;
  s->baud_rate = 9600;
  s->parity = PARITY_NONE;
  s->stop_bits = STOP_1_BIT;

  /* 6. System Settings */
  s->display_speed = 3;     /* Filter level 4 */
  s->backlight_mode = 1;    /* Always ON */
  s->backlight_timeout = 5; /* 5 minutes */
  s->backlight_state = 1;   /* ON */
  s->contrast = 0x0C;       /* ST7565 default contrast */
  s->password = 0;

  /* 7. Maintenance / Test or Calibration Mode */
  s->measure_mode = 0;      /* 0 = Real Probe */
  s->relay_safe_state = 0;  /* Relays OFF during probe fault */
  s->last_measure_type = 0; /* 0 = COND default */
  s->last_sub_bar_mode = 0; /* 0 = Sub-bar mode 1 (Temp & K) */

  /* 8. Sample Test Defaults: zeroed (no demo values) */
  s->sample_a = 0.0f;
  s->sample_b = 0.0f;
  s->sample_c = 0.0f;
  s->sample_d = 0.0f;

  /* 9. RS-485 Digital Sensor Defaults */
  static const uint16_t k_def_reg[UCHAN_COUNT] = {13, 0, 0, 0, 0, 0};
  static const uint8_t k_def_fmt[UCHAN_COUNT] = {
      TURB_FMT_UINT32_ABCD, TURB_FMT_INT16,       TURB_FMT_INT16,
      TURB_FMT_UINT16,      TURB_FMT_UINT32_ABCD, TURB_FMT_UINT32_ABCD};
  static const uint8_t k_def_scale[UCHAN_COUNT] = {
      TURB_SCALE_1000, TURB_SCALE_100, TURB_SCALE_1,
      TURB_SCALE_100,  TURB_SCALE_10,  TURB_SCALE_10};
  static const float k_def_min[UCHAN_COUNT] = {0.0f,  0.0f, -2000.0f,
                                               0.0f,  0.0f, 0.0f};
  static const float k_def_max[UCHAN_COUNT] = {400.0f, 14.0f,  2000.0f,
                                               20.0f,  1000.0f, 1000.0f};
  memset(s->uchan, 0, sizeof(s->uchan));
  for (uint8_t u = 0; u < UCHAN_COUNT; u++) {
    s->uchan[u].factor = 1.0000f;
    s->uchan[u].reg_addr = k_def_reg[u];
    s->uchan[u].data_fmt = k_def_fmt[u];
    s->uchan[u].scale = k_def_scale[u];
    s->uchan[u].min_range = k_def_min[u];
    s->uchan[u].max_range = k_def_max[u];
  }
  s->turb_slave_addr = 3;
  s->modbus_float_order = MODBUS_FMT_INT16;
  s->cond_slave_addr = 2;
  s->sensor_count = 2;
  memset(s->sensor_ids, 0, sizeof(s->sensor_ids));
  s->sensor_ids[0] = 2;
  s->sensor_ids[1] = 3;
  memset(s->sensor_types, SENSOR_TYPE_AUTO, sizeof(s->sensor_types));

  /* 10. Individual Sensor Max Ranges */
  s->cond_max_range = 30000.0f;
  s->res_max_range = 18200000.0f;
  s->tds_max_range = 15000.0f;
  s->sal_max_range = 70.0f;
  s->temp_min_range = -10.0f;
  s->temp_max_range = 130.0f;

  /* 11. Universal EC/Multi-Param Modbus Map (default: Ch 4 Slave 2 map) */
  s->ec_func_code = 0; /* FC03 */
  s->ec_data_fmt = TURB_FMT_INT32_ABCD;
  s->ec_reg_addr[0] = 0;  s->ec_scale[0] = TURB_SCALE_10;   /* EC: /10 (1 dec) */
  s->ec_reg_addr[1] = 2;  s->ec_scale[1] = TURB_SCALE_10;   /* Temp: /10 (1 dec) */
  s->ec_reg_addr[2] = 4;  s->ec_scale[2] = TURB_SCALE_1;    /* Res: x1 (Ohms) */
  s->ec_reg_addr[3] = 8;  s->ec_scale[3] = TURB_SCALE_10;   /* TDS: /10 (1 dec) */
  s->ec_reg_addr[4] = 10; s->ec_scale[4] = TURB_SCALE_100;  /* Sal: /100 (2 dec) */

  s->crc =
      crc16_modbus((const uint8_t *)s, sizeof(settings_t) - sizeof(uint16_t));
}

float ntc10k_to_c(float ohms) {
  if (ohms <= 10.0f || ohms >= 1000000.0f) {
    return -999.0f; /* Invalid */
  }
  /* ASSUMPTION: Standard NTC 10k thermistor with Beta=3950 */
  float steinhart = (1.0f / NTC_T25) + (1.0f / NTC_BETA) * logf(ohms / NTC_R25);
  float temp_c = (1.0f / steinhart) - 273.15f;
  return temp_c;
}

float pt1000_to_c(float ohms) {
  if (ohms <= 100.0f || ohms >= 4000.0f) {
    return -999.0f;
  }
  /* IEC 60751: R(T) = R0 * (1 + A * T + B * T^2) for T >= 0 C
   * Exact quadratic inversion:
   *   T = (-A + sqrt(A^2 - 4 * B * (1 - R / 1000))) / (2 * B)
   * where A = 3.9083e-3, B = -5.775e-7
   */
  float radicand = 1.52748e-5f - 4.0f * (-5.775e-7f) * (1.0f - (ohms / 1000.0f));
  if (radicand < 0.0f) radicand = 0.0f;
  return (-3.9083e-3f + sqrtf(radicand)) / (2.0f * -5.775e-7f);
}

static float apply_calibration_pts(float val, const float *std_pts,
                                   const float *raw_pts, uint8_t count) {
  /* If multi-point calibration is configured, apply piecewise linear
   * interpolation */
  if (count >= 2) {
    if (val <= raw_pts[0]) {
      if (raw_pts[0] > 0.0f)
        return val * (std_pts[0] / raw_pts[0]);
      return val;
    }
    for (uint8_t i = 0; i < count - 1; i++) {
      if (val <= raw_pts[i + 1]) {
        float span_raw = raw_pts[i + 1] - raw_pts[i];
        if (span_raw <= 0.0001f)
          span_raw = 0.0001f;
        float t = (val - raw_pts[i]) / span_raw;
        return std_pts[i] + t * (std_pts[i + 1] - std_pts[i]);
      }
    }
    /* Extrapolate from the last segment */
    uint8_t last = count - 1;
    float span_raw = raw_pts[last] - raw_pts[last - 1];
    if (span_raw <= 0.0001f)
      span_raw = 0.0001f;
    float slope = (std_pts[last] - std_pts[last - 1]) / span_raw;
    return std_pts[last] + slope * (val - raw_pts[last]);
  } else if (count == 1) {
    /* Single point standard ratio scaling */
    if (raw_pts[0] > 0.0f) {
      return val * (std_pts[0] / raw_pts[0]);
    }
  }

  return val;
}

static float get_chan_val(const meter_reading_t *out, uint8_t chan) {
  switch (chan) {
  case CURRENT_CHAN_COND:
    return out->cond_us;
  case CURRENT_CHAN_TEMP:
    return out->temp_c;
  case CURRENT_CHAN_RES:
    return out->res_mohm_cm;
  case CURRENT_CHAN_TDS:
    return out->tds_ppm;
  case CURRENT_CHAN_SAL:
    return out->sal_ppt;
  case CURRENT_CHAN_TURB:
  case CURRENT_CHAN_PH:
  case CURRENT_CHAN_ORP:
  case CURRENT_CHAN_RCH:
  case CURRENT_CHAN_BOD:
  case CURRENT_CHAN_COD:
    return out->uchan_val[chan - CURRENT_CHAN_TURB];
  default:
    return 0.0f;
  }
}

static float calc_ma(float val, float min_v, float max_v, uint8_t type) {
  float span = max_v - min_v;
  if (fabsf(span) <= 0.0001f)
    span = 1.0f;
  float norm = (val - min_v) / span;
  if (norm < 0.0f)
    norm = 0.0f;
  if (norm > 1.0f)
    norm = 1.0f;
  if (type == CURRENT_4_20MA)
    return 4.0f + (norm * 16.0f);
  else
    return norm * 20.0f;
}

static float get_metric(const meter_reading_t *r, uint8_t func) {
  switch (func) {
  case RELAY_FUNC_COND:
    return r->cond_us;
  case RELAY_FUNC_TEMP:
    return r->temp_c;
  case RELAY_FUNC_RES:
    return r->res_mohm_cm;
  case RELAY_FUNC_TDS:
    return r->tds_ppm;
  case RELAY_FUNC_SAL:
    return r->sal_ppt;
  case RELAY_FUNC_TURB:
  case RELAY_FUNC_PH:
  case RELAY_FUNC_ORP:
  case RELAY_FUNC_RCH:
  case RELAY_FUNC_BOD:
  case RELAY_FUNC_COD:
    return r->uchan_val[func - RELAY_FUNC_TURB];
  default:
    return 0.0f;
  }
}

static uint8_t eval_alarm(float val, float on_val, float off_val,
                          uint8_t current_state) {
  if (on_val > off_val) {
    /* High Alarm: Turn ON when value >= on_val; turn OFF when value <= off_val
     */
    if (val >= on_val)
      return 1;
    if (val <= off_val)
      return 0;
    return current_state;
  } else {
    /* Low Alarm: Turn ON when value <= on_val; turn OFF when value >= off_val
     */
    if (val <= on_val)
      return 1;
    if (val >= off_val)
      return 0;
    return current_state;
  }
}

static float s_filtered_cond = 0.0f;
static float s_steady_cond = 0.0f;
static bool s_first_sample = true;

static float s_filtered_uchan[UCHAN_COUNT];
static float s_steady_uchan[UCHAN_COUNT];
static bool s_first_uchan[UCHAN_COUNT] = {true, true, true, true, true, true};

static void compute_uchan(uint8_t ch, const settings_t *s,
                          meter_reading_t *out) {
  float raw_v = uchan_get_val(ch);
  bool fault = uchan_is_fault(ch);
  out->uchan_fault[ch] = fault;
  out->uchan_raw[ch] = raw_v;

  if (fault) {
    out->uchan_val[ch] = 0.0f;
    s_filtered_uchan[ch] = 0.0f;
    s_steady_uchan[ch] = 0.0f;
    s_first_uchan[ch] = true;
    return;
  }

  const rs485_uchan_cfg_t *c = &s->uchan[ch];
  float cal_v = apply_calibration_pts(raw_v, c->cal_std, c->cal_raw, c->cal_count);
  float val = (cal_v * c->factor) + c->offset;
  if (ch != UCHAN_ORP && val < 0.0f)
    val = 0.0f;

  uint8_t filter_level = (s->display_speed >= 2) ? s->display_speed : 4;
  if (s_first_uchan[ch]) {
    s_filtered_uchan[ch] = val;
    s_steady_uchan[ch] = val;
    s_first_uchan[ch] = false;
  } else {
    s_filtered_uchan[ch] += (val - s_filtered_uchan[ch]) / (float)filter_level;
    float deadband = fabsf(s_steady_uchan[ch]) * 0.004f;
    if (deadband < 0.01f)
      deadband = 0.01f;
    float diff = s_filtered_uchan[ch] - s_steady_uchan[ch];
    if (diff > deadband || diff < -deadband) {
      s_steady_uchan[ch] = s_filtered_uchan[ch];
    }
  }
  out->uchan_val[ch] = s_steady_uchan[ch];
}

void meter_compute(float cell_ohms, float temp_ohms, const settings_t *s,
                   meter_reading_t *out) {
  (void)cell_ohms;
  (void)temp_ohms;
  if (!s || !out)
    return;
  memset(out, 0, sizeof(meter_reading_t));

  /* Universal Single-Channel RS-485 sensors (TURB, PH, ORP, RCH, BOD, COD) */
  for (uint8_t ch = 0; ch < UCHAN_COUNT; ch++) {
    compute_uchan(ch, s, out);
  }
  out->turb_ntu = out->uchan_val[UCHAN_TURB];
  out->turb_raw_ntu = out->uchan_raw[UCHAN_TURB];
  out->fault_turb = out->uchan_fault[UCHAN_TURB];

  /* RS-485 Digital Conductivity Sensor (Slave 2: EC, Temp, Res, TDS, Sal) */
  const cond_rs485_t *rs = cond_rs485_get();
  if (!rs || rs->fault) {
    out->fault_open = true;
    out->fault_temp = true;
    s_filtered_cond = 0.0f;
    s_steady_cond = 0.0f;
    s_first_sample = true;
    out->current1_ma =
        calc_ma(get_chan_val(out, s->curr1_chan), s->curr1_min_val,
                s->curr1_max_val, s->curr1_type);
    out->current2_ma =
        calc_ma(get_chan_val(out, s->curr2_chan), s->curr2_min_val,
                s->curr2_max_val, s->curr2_type);
    return;
  }

  /* 1. Temperature Calculation (RS-485 sensor or manual override) */
  float temp_c = (s->temp_probe_type == TEMP_PROBE_MANUAL)
                     ? s->manual_temp
                     : (rs->temp_c + s->temp_cal_offset);
  if (temp_c < s->temp_min_range || temp_c > s->temp_max_range) {
    out->fault_temp = true;
  }
  out->temp_c = temp_c;
  out->temp_f = out->fault_temp ? 0.0f : ((temp_c * 1.8f) + 32.0f);
  out->temp_ohms = (rs->temp_ohms > 0.0f) ? rs->temp_ohms : 1000.0f;

  /* 2. Conductivity (Reg 0-1, /10 uS/cm) + optional calibration & Display Speed */
  out->cond_raw_us = rs->ec_us;
  float cal_ec = apply_calibration_pts(rs->ec_us, s->cal_std, s->cal_raw,
                                       s->cal_points_count);
  float ec = (cal_ec * s->ec_factor) + s->ec_offset;
  if (ec < 0.0f)
    ec = 0.0f;

  uint8_t filter_level = (s->display_speed >= 2) ? s->display_speed : 4;
  if (s_first_sample || s_filtered_cond <= 0.0f) {
    s_filtered_cond = ec;
    s_steady_cond = ec;
    s_first_sample = false;
  } else {
    s_filtered_cond += (ec - s_filtered_cond) / (float)filter_level;
    float deadband = s_steady_cond * 0.004f;
    if (deadband < 0.2f)
      deadband = 0.2f;
    float diff = s_filtered_cond - s_steady_cond;
    if (diff > deadband || diff < -deadband) {
      s_steady_cond = s_filtered_cond;
    }
  }
  ec = s_steady_cond;
  if (ec < 0.05f)
    ec = 0.0f;
  out->cond_us = ec;

  /* 3. Resistance / Resistivity (Reg 4-5 in Ohms -> MOhm.cm) */
  out->cell_ohms = (rs->res_ohms > 0.0f)
                       ? rs->res_ohms
                       : ((ec > 0.001f) ? (1000000.0f / ec) : 1.0f);
  out->res_mohm_cm = (rs->res_ohms > 0.0f)
                         ? (rs->res_ohms / 1000000.0f)
                         : ((ec > 0.0001f) ? (1.0f / ec) : 0.0f);

  /* 4. TDS (Reg 8-9, /10 mg/L) & Salinity (Reg 10-11, /100 PPT) */
  out->tds_ppm = rs->tds_ppm;
  out->sal_ppt = rs->sal_ppt;

  /* 5. Out-of-range detection against configured individual sensor ranges */
  if (ec > s->cond_max_range || out->cell_ohms > s->res_max_range ||
      out->tds_ppm > s->tds_max_range || out->sal_ppt > s->sal_max_range) {
    out->out_of_range = true;
  }
  for (uint8_t ch = 0; ch < UCHAN_COUNT; ch++) {
    if (!out->uchan_fault[ch] &&
        (out->uchan_val[ch] < s->uchan[ch].min_range ||
         out->uchan_val[ch] > s->uchan[ch].max_range)) {
      out->out_of_range = true;
    }
  }

  /* 6. Current Outputs calculation */
  out->current1_ma = calc_ma(get_chan_val(out, s->curr1_chan), s->curr1_min_val,
                             s->curr1_max_val, s->curr1_type);
  out->current2_ma = calc_ma(get_chan_val(out, s->curr2_chan), s->curr2_min_val,
                             s->curr2_max_val, s->curr2_type);
}

void relay_step(meter_reading_t *r, const settings_t *s, uint32_t now_ms) {
  if (!r || !s)
    return;

  bool r1_fault = (s->relay1_func >= RELAY_FUNC_TURB)
                      ? r->uchan_fault[s->relay1_func - RELAY_FUNC_TURB]
                      : (r->fault_open || r->fault_short);
  bool r2_fault = (s->relay2_func >= RELAY_FUNC_TURB)
                      ? r->uchan_fault[s->relay2_func - RELAY_FUNC_TURB]
                      : (r->fault_open || r->fault_short);

  /* Relay 1 evaluation */
  if (s->relay_safe_state == 0 && r1_fault &&
      s->relay1_func != RELAY_FUNC_WASH) {
    r->relay1_state = 0;
  } else if (s->relay1_func == RELAY_FUNC_WASH) {
    uint32_t period_ms = (uint32_t)s->relay1_wash_int_min * 60000UL;
    uint32_t active_ms = (uint32_t)s->relay1_wash_time_s * 1000UL;
    if (period_ms == 0)
      period_ms = 60000UL;
    uint32_t phase = now_ms % period_ms;
    r->relay1_state = (phase < active_ms) ? 1 : 0;
  } else {
    r->relay1_state =
        eval_alarm(get_metric(r, s->relay1_func), s->relay1_on_val,
                   s->relay1_off_val, r->relay1_state);
  }

  /* Relay 2 evaluation */
  if (s->relay_safe_state == 0 && r2_fault &&
      s->relay2_func != RELAY_FUNC_WASH) {
    r->relay2_state = 0;
  } else if (s->relay2_func == RELAY_FUNC_WASH) {
    uint32_t period_ms = (uint32_t)s->relay2_wash_int_min * 60000UL;
    uint32_t active_ms = (uint32_t)s->relay2_wash_time_s * 1000UL;
    if (period_ms == 0)
      period_ms = 60000UL;
    uint32_t phase = now_ms % period_ms;
    r->relay2_state = (phase < active_ms) ? 1 : 0;
  } else {
    r->relay2_state =
        eval_alarm(get_metric(r, s->relay2_func), s->relay2_on_val,
                   s->relay2_off_val, r->relay2_state);
  }
}

/* Modbus CRC-16 (Polynomial 0xA001) */
uint16_t crc16_modbus(const uint8_t *buf, uint16_t len) {
  uint16_t crc = 0xFFFF;
  for (uint16_t i = 0; i < len; i++) {
    crc ^= (uint16_t)buf[i];
    for (uint8_t b = 0; b < 8; b++) {
      if (crc & 0x0001) {
        crc = (crc >> 1) ^ 0xA001;
      } else {
        crc >>= 1;
      }
    }
  }
  return crc;
}

/* Encode 32-bit Modbus value: Float32 or x100 Signed/Unsigned Int32 (CDAB or ABCD) */
static void encode_modbus_val(float val, uint8_t fmt, uint8_t *out) {
  uint32_t raw = 0;

  if (fmt == MODBUS_FMT_INT32_CDAB || fmt == MODBUS_FMT_INT32_ABCD) {
    float scaled = val * 100.0f;
    int32_t s32 = (scaled >= 0.0f) ? (int32_t)(scaled + 0.5f)
                                   : (int32_t)(scaled - 0.5f);
    raw = (uint32_t)s32;
  } else if (fmt == MODBUS_FMT_UINT32_CDAB || fmt == MODBUS_FMT_UINT32_ABCD) {
    float scaled = (val > 0.0f) ? (val * 100.0f) : 0.0f;
    raw = (uint32_t)(scaled + 0.5f);
  } else {
    memcpy(&raw, &val, sizeof(raw));
  }

  /* Odd enum = Big-Endian ABCD (1234); even enum = Word-Swapped CDAB (3412) */
  if (fmt & 1U) {
    out[0] = (uint8_t)((raw >> 24) & 0xFFU); /* A */
    out[1] = (uint8_t)((raw >> 16) & 0xFFU); /* B */
    out[2] = (uint8_t)((raw >> 8) & 0xFFU);  /* C */
    out[3] = (uint8_t)(raw & 0xFFU);         /* D */
  } else {
    out[0] = (uint8_t)((raw >> 8) & 0xFFU);  /* C */
    out[1] = (uint8_t)(raw & 0xFFU);         /* D */
    out[2] = (uint8_t)((raw >> 24) & 0xFFU); /* A */
    out[3] = (uint8_t)((raw >> 16) & 0xFFU); /* B */
  }
}

uint16_t modbus_handle(const uint8_t *rx, uint16_t rx_len, uint8_t *tx,
                       const meter_reading_t *r, const settings_t *s) {
  if (!rx || !tx || !r || !s || rx_len < 8)
    return 0;

  /* Verify CRC16 */
  uint16_t rx_crc = (uint16_t)rx[rx_len - 2] | ((uint16_t)rx[rx_len - 1] << 8);
  if (crc16_modbus(rx, rx_len - 2) != rx_crc)
    return 0;

  /* Verify Slave Address */
  if (rx[0] != s->slave_addr && rx[0] != 0)
    return 0;

  uint8_t fc = rx[1];
  if (fc != 0x04 && fc != 0x03) /* Support both FC04 Input & FC03 Holding Registers */
  {
    tx[0] = rx[0];
    tx[1] = fc | 0x80;
    tx[2] = 0x01; /* Illegal Function */
    uint16_t crc = crc16_modbus(tx, 3);
    tx[3] = (uint8_t)(crc & 0xFF);
    tx[4] = (uint8_t)(crc >> 8);
    return 5;
  }

  uint16_t start_reg = ((uint16_t)rx[2] << 8) | rx[3];
  uint16_t reg_count = ((uint16_t)rx[4] << 8) | rx[5];

  if (reg_count < 1 || reg_count > 16 || (start_reg + reg_count) > 16) {
    tx[0] = rx[0];
    tx[1] = fc | 0x80;
    tx[2] = 0x02; /* Illegal Data Address */
    uint16_t crc = crc16_modbus(tx, 3);
    tx[3] = (uint8_t)(crc & 0xFF);
    tx[4] = (uint8_t)(crc >> 8);
    return 5;
  }

  /* Build register memory map: 16 registers (32 bytes) */
  uint8_t reg_bytes[32];
  memset(reg_bytes, 0, sizeof(reg_bytes));

  /* Guarantee 0.0 values across all real-time registers if probe/data is
   * missing */
  float m_temp =
      (r->cell_ohms <= 0.0f || r->temp_c < -40.0f) ? 0.0f : r->temp_c;
  float m_cond =
      (r->cell_ohms <= 0.0f || r->cond_us <= 0.0001f) ? 0.0f : r->cond_us;
  float m_res =
      (r->cell_ohms <= 0.0f || r->cond_us <= 0.0001f) ? 0.0f : r->res_mohm_cm;
  float m_tds =
      (r->cell_ohms <= 0.0f || r->cond_us <= 0.0001f) ? 0.0f : r->tds_ppm;
  float m_sal =
      (r->cell_ohms <= 0.0f || r->cond_us <= 0.0001f) ? 0.0f : r->sal_ppt;
  float m_turb = r->fault_turb ? 0.0f : r->turb_ntu;
  uint8_t fo = s->modbus_float_order;

  /* Reg 0..1: Temperature (C) */
  encode_modbus_val(m_temp, fo, &reg_bytes[0]);

  /* Reg 2..3: Conductivity (uS/cm) */
  encode_modbus_val(m_cond, fo, &reg_bytes[4]);

  /* Reg 4..5: Resistivity (M-Ohm*cm) */
  encode_modbus_val(m_res, fo, &reg_bytes[8]);

  /* Reg 6..7: Sample Test Formula FVALUE */
  encode_modbus_val(r->sample_fval, fo, &reg_bytes[12]);

  /* Reg 8..9: Turbidity (NTU) */
  encode_modbus_val(m_turb, fo, &reg_bytes[16]);

  /* Reg 12..13: TDS (ppm) */
  encode_modbus_val(m_tds, fo, &reg_bytes[24]);

  /* Reg 14..15: Salinity (ppt) */
  encode_modbus_val(m_sal, fo, &reg_bytes[28]);

  uint8_t byte_count = (uint8_t)(reg_count * 2);
  tx[0] = rx[0];
  tx[1] = fc;
  tx[2] = byte_count;

  uint16_t offset = (uint16_t)(start_reg * 2);
  for (uint8_t i = 0; i < byte_count; i++) {
    tx[3 + i] = reg_bytes[offset + i];
  }

  uint16_t crc = crc16_modbus(tx, 3 + byte_count);
  tx[3 + byte_count] = (uint8_t)(crc & 0xFF);
  tx[4 + byte_count] = (uint8_t)(crc >> 8);

  return (uint16_t)(5 + byte_count);
}
