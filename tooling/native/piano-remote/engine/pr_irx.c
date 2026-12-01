/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * irext glue (tooling/ir/SPEC.md §2): one remote open at a time — ir_binary_open →
 * ir_decode → ir_close per send, serialised with a pthread mutex. The vendored decoder is
 * built WITHOUT BOARD_PC, so it uses our blob pointer directly (no copy) — the loaded
 * irlib.bin image stays alive across the whole call.
 * AC state application maps PrAcState → t_remote_ac_status; the AC function codes map
 * 0..5 → irext key codes 0,1,2,3,9,10 (SPEC §2). Key tables are built from the KEY_*
 * defines in the vendored headers with zh labels.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "ir_decode.h"

#include "pr_internal.h"

static pthread_mutex_t g_irx_lock = PTHREAD_MUTEX_INITIALIZER;
static UINT16 g_ud[USER_DATA_SIZE / sizeof(UINT16)];   /* 1024 durations = USER_DATA_SIZE bytes */

/* ---- AC state mapping ---- */

static void map_ac(const PrAcState *st, t_remote_ac_status *out)
{
  memset(out, 0, sizeof(*out));
  out->ac_power = st->power ? AC_POWER_OFF : AC_POWER_ON;

  int mode = st->mode;
  if (mode < AC_MODE_COOL) mode = AC_MODE_COOL;
  if (mode > AC_MODE_DRY)  mode = AC_MODE_DRY;
  out->ac_mode = (t_ac_mode)mode;

  int temp = st->temp;
  if (temp < 16) temp = 16;
  if (temp > 30) temp = 30;
  out->ac_temp = (t_ac_temperature)(AC_TEMP_16 + (temp - 16));

  out->ac_wind_dir = st->swing ? AC_SWING_OFF : AC_SWING_ON;

  int fan = st->fan;
  if (fan < AC_WS_AUTO) fan = AC_WS_AUTO;
  if (fan > AC_WS_HIGH) fan = AC_WS_HIGH;
  out->ac_wind_speed = (t_ac_wind_speed)fan;

  out->change_wind_direction = 0;
}

/* function 0 power 1 mode 2 temp-up 3 temp-down 4 fan 5 swing → irext key code */
static int ac_function_key(int function)
{
  switch (function) {
    case 0: return KEY_AC_POWER;
    case 1: return KEY_AC_MODE_SWITCH;
    case 2: return KEY_AC_TEMP_PLUS;
    case 3: return KEY_AC_TEMP_MINUS;
    case 4: return KEY_AC_WIND_SPEED;
    case 5: return KEY_AC_WIND_SWING;
    default: return -1;
  }
}

/* ---- per-category key tables (built from the vendored KEY_* / key-value enums) ---- */

typedef struct { unsigned char code; const char *label; } IrxKey;

static const IrxKey k_keys_ac[] = {
  { KEY_AC_POWER,        "电源" },
  { KEY_AC_MODE_SWITCH,  "模式" },
  { KEY_AC_TEMP_PLUS,    "温度+" },
  { KEY_AC_TEMP_MINUS,   "温度-" },
  { KEY_AC_WIND_SPEED,   "风速" },
  { KEY_AC_WIND_SWING,   "摆风" },
};

static const IrxKey k_keys_tv[] = {
  { KEY_TV_POWER,      "电源" },
  { KEY_TV_MUTE,       "静音" },
  { KEY_TV_UP,         "上" },
  { KEY_TV_DOWN,       "下" },
  { KEY_TV_LEFT,       "左" },
  { KEY_TV_RIGHT,      "右" },
  { KEY_TV_OK,         "OK" },
  { KEY_TV_VOL_PLUS,   "音量+" },
  { KEY_TV_VOL_MINUS,  "音量-" },
  { KEY_TV_BACK,       "返回" },
  { KEY_TV_INPUT,      "信号源" },
  { KEY_TV_MENU,       "菜单" },
  { KEY_TV_HOME,       "主页" },
  { KEY_TV_SETTINGS,   "设置" },
  { TV_0, "0" }, { TV_1, "1" }, { TV_2, "2" }, { TV_3, "3" }, { TV_4, "4" },
  { TV_5, "5" }, { TV_6, "6" }, { TV_7, "7" }, { TV_8, "8" }, { TV_9, "9" },
};

static const IrxKey k_keys_stb[] = {
  { KEY_STB_POWER,     "电源" },
  { KEY_STB_MUTE,      "静音" },
  { KEY_STB_UP,        "上" },
  { KEY_STB_DOWN,      "下" },
  { KEY_STB_LEFT,      "左" },
  { KEY_STB_RIGHT,     "右" },
  { KEY_STB_OK,        "OK" },
  { KEY_STB_VOL_PLUS,  "音量+" },
  { KEY_STB_VOL_MINUS, "音量-" },
  { KEY_STB_BACK,      "返回" },
  { KEY_STB_INPUT,     "信号源" },
  { KEY_STB_MENU,      "菜单" },
  { KEY_STB_PAGE_UP,   "上页" },
  { KEY_STB_PAGE_DOWN, "下页" },
  { STB_0, "0" }, { STB_1, "1" }, { STB_2, "2" }, { STB_3, "3" }, { STB_4, "4" },
  { STB_5, "5" }, { STB_6, "6" }, { STB_7, "7" }, { STB_8, "8" }, { STB_9, "9" },
};

static const IrxKey k_keys_netbox[] = {
  { KEY_NETBOX_POWER,     "电源" },
  { KEY_NETBOX_UP,        "上" },
  { KEY_NETBOX_DOWN,      "下" },
  { KEY_NETBOX_LEFT,      "左" },
  { KEY_NETBOX_RIGHT,     "右" },
  { KEY_NETBOX_OK,        "OK" },
  { KEY_NETBOX_VOL_PLUS,  "音量+" },
  { KEY_NETBOX_VOL_MINUS, "音量-" },
  { KEY_NETBOX_BACK,      "返回" },
  { KEY_NETBOX_MENU,      "菜单" },
  { KEY_NETBOX_HOME,      "主页" },
};

static const IrxKey k_keys_iptv[] = {
  { KEY_IPTV_POWER,     "电源" },
  { KEY_IPTV_MUTE,      "静音" },
  { KEY_IPTV_UP,        "上" },
  { KEY_IPTV_DOWN,      "下" },
  { KEY_IPTV_LEFT,      "左" },
  { KEY_IPTV_RIGHT,     "右" },
  { KEY_IPTV_OK,        "OK" },
  { KEY_IPTV_VOL_PLUS,  "音量+" },
  { KEY_IPTV_VOL_MINUS, "音量-" },
  { KEY_IPTV_BACK,      "返回" },
  { KEY_IPTV_INPUT,     "信号源" },
  { KEY_IPTV_MENU,      "菜单" },
  { KEY_IPTV_PAGE_UP,   "上页" },
  { KEY_IPTV_PAGE_DOWN, "下页" },
  { 14, "0" }, { 15, "1" }, { 16, "2" }, { 17, "3" }, { 18, "4" },
  { 19, "5" }, { 20, "6" }, { 21, "7" }, { 22, "8" }, { 23, "9" },
};

static const IrxKey k_keys_dvd[] = {
  { KEY_DVD_POWER,       "电源" },
  { KEY_DVD_UP,          "上" },
  { KEY_DVD_DOWN,        "下" },
  { KEY_DVD_LEFT,        "左" },
  { KEY_DVD_RIGHT,       "右" },
  { KEY_DVD_OK,          "OK" },
  { KEY_DVD_VOL_PLUS,    "音量+" },
  { KEY_DVD_VOL_MINUS,   "音量-" },
  { KEY_DVD_PLAY,        "播放" },
  { KEY_DVD_PAUSE,       "暂停" },
  { KEY_DVD_EJECT,       "弹出" },
  { KEY_DVD_REWIND,      "快退" },
  { KEY_DVD_FASTFORWARD, "快进" },
  { KEY_DVD_MENU,        "菜单" },
};

static const IrxKey k_keys_fan[] = {
  { KEY_FAN_POWER,      "电源" },
  { KEY_FAN_WIND_PLUS,  "风速+" },
  { KEY_FAN_WIND_MUNIS, "风速-" },
  { KEY_FAN_SWING,      "摆风" },
  { KEY_FAN_WIND_SPEED, "风速" },
  { KEY_FAN_WIND_TYPE,  "风向" },
};

static const IrxKey k_keys_projector[] = {
  { KEY_PROJECTOR_POWER,    "电源" },
  { KEY_PROJECTOR_UP,       "上" },
  { KEY_PROJECTOR_DOWN,     "下" },
  { KEY_PROJECTOR_LEFT,     "左" },
  { KEY_PROJECTOR_RIGHT,    "右" },
  { KEY_PROJECTOR_OK,       "OK" },
  { KEY_PROJECTOR_VOL_PLUS, "音量+" },
  { KEY_PROJECTOR_VOL_MINUS,"音量-" },
  { KEY_PROJECTOR_ZOOM_OUT, "缩小" },
  { KEY_PROJECTOR_MENU,     "菜单" },
  { KEY_PROJECTOR_ZOOM_IN,  "放大" },
  { KEY_PROJECTOR_BACK,     "返回" },
};

static const IrxKey k_keys_stereo[] = {
  { KEY_STEREO_POWER,    "电源" },
  { KEY_STEREO_UP,       "上" },
  { KEY_STEREO_DOWN,     "下" },
  { KEY_STEREO_LEFT,     "左" },
  { KEY_STEREO_RIGHT,    "右" },
  { KEY_STEREO_OK,       "OK" },
  { KEY_STEREO_VOL_PLUS, "音量+" },
  { KEY_STEREO_VOL_MINUS,"音量-" },
  { KEY_STEREO_MUTE,     "静音" },
  { KEY_STEREO_MENU,     "菜单" },
};

static const IrxKey k_keys_light[] = {
  { KEY_BULB_POWER,            "电源" },
  { KEY_BULB_COLOR_1,          "彩光1" },
  { KEY_BULB_COLOR_2,          "彩光2" },
  { KEY_BULB_COLOR_3,          "彩光3" },
  { KEY_BULB_COLOR_4,          "彩光4" },
  { KEY_BULB_COLOR_0,          "暖光" },
  { KEY_BULB_BRIGHT_PLUS,      "亮度+" },
  { KEY_BULB_BRIGHT_MINUS,     "亮度-" },
  { KEY_BULB_BRIGHT_POWER_ON,  "开灯" },
  { KEY_BULB_BRIGHT_RAINBOW,   "彩虹" },
  { KEY_BULB_BRIGHT_POWER_OFF, "关灯" },
};

static const IrxKey k_keys_bstb[] = {
  { KEY_STB_POWER,     "电源" },
  { KEY_STB_MUTE,      "静音" },
  { KEY_STB_UP,        "上" },
  { KEY_STB_DOWN,      "下" },
  { KEY_STB_LEFT,      "左" },
  { KEY_STB_RIGHT,     "右" },
  { KEY_STB_OK,        "OK" },
  { KEY_STB_VOL_PLUS,  "音量+" },
  { KEY_STB_VOL_MINUS, "音量-" },
  { KEY_STB_BACK,      "返回" },
  { KEY_STB_INPUT,     "信号源" },
  { KEY_STB_MENU,      "菜单" },
  { KEY_STB_PAGE_UP,   "上页" },
  { KEY_STB_PAGE_DOWN, "下页" },
  { 14, "0" }, { 15, "1" }, { 16, "2" }, { 17, "3" }, { 18, "4" },
  { 19, "5" }, { 20, "6" }, { 21, "7" }, { 22, "8" }, { 23, "9" },
};

static const IrxKey k_keys_cleanrobot[] = {
  { KEY_CLEANROBOT_POWER,    "电源" },
  { KEY_CLEANROBOT_FOWWARD,  "前进" },
  { KEY_CLEANROBOT_BACKWARD, "后退" },
  { KEY_CLEANROBOT_LEFT,     "左移" },
  { KEY_CLEANROBOT_RIGHT,    "右移" },
  { KEY_CLEANROBOT_START,    "启动" },
  { KEY_CLEANROBOT_STOP,     "停止" },
  { KEY_CLEANROBOT_AUTO,     "自动" },
  { KEY_CLEANROBOT_SPOT,     "定点" },
  { KEY_CLEANROBOT_SPEED,    "速度" },
  { KEY_CLEANROBOT_TIMER,    "定时" },
  { KEY_CLEANROBOT_CHARGE,   "回充" },
  { KEY_CLEANROBOT_PRESERVE, "保鲜" },
};

static const IrxKey k_keys_aircleaner[] = {
  { KEY_AIRCLEANER_POWER,       "电源" },
  { KEY_AIRCLEANER_ION,         "负离子" },
  { KEY_AIRCLEANER_AUTO,        "自动" },
  { KEY_AIRCLEANER_WIND_SPEED,  "风速" },
  { KEY_AIRCLEANER_MODE_SWITCH, "模式" },
  { KEY_AIRCLEANER_TIMER,       "定时" },
  { KEY_AIRCLEANER_LIGHT,       "灯光" },
  { KEY_AIRCLEANER_FORCE,       "强力" },
};

static const IrxKey k_keys_dyson[] = {
  { KEY_DYSON_POWER,           "电源" },
  { KEY_DYSON_WIND_SPEED_PLUS, "风速+" },
  { KEY_DYSON_WIND_SPEED_MINUS,"风速-" },
  { KEY_DYSON_TIMER_MINUS,     "定时-" },
  { KEY_DYSON_TIMER_PLUS,      "定时+" },
  { KEY_DYSON_AUTO,            "自动" },
  { KEY_DYSON_TEMP_PLUS,       "温度+" },
  { KEY_DYSON_TEMP_MINUS,      "温度-" },
  { KEY_DYSON_SWING,           "摆风" },
  { KEY_DYSON_DIFFUSION,       "扩散" },
  { KEY_DYSON_FAV,             "收藏" },
  { KEY_DYSON_TIMER,           "定时" },
  { KEY_DYSON_SLEEP,           "睡眠" },
  { KEY_DYSON_COOL,            "凉风" },
};

#define k_nelem(a) (sizeof(a) / sizeof((a)[0]))

static const IrxKey *key_table(int cat, int *n)
{
  *n = 0;
  switch (cat) {
    case REMOTE_CATEGORY_AC:               *n = (int)k_nelem(k_keys_ac);         return k_keys_ac;
    case REMOTE_CATEGORY_TV:               *n = (int)k_nelem(k_keys_tv);         return k_keys_tv;
    case REMOTE_CATEGORY_STB:              *n = (int)k_nelem(k_keys_stb);        return k_keys_stb;
    case REMOTE_CATEGORY_NETBOX:           *n = (int)k_nelem(k_keys_netbox);     return k_keys_netbox;
    case REMOTE_CATEGORY_IPTV:             *n = (int)k_nelem(k_keys_iptv);       return k_keys_iptv;
    case REMOTE_CATEGORY_DVD:              *n = (int)k_nelem(k_keys_dvd);        return k_keys_dvd;
    case REMOTE_CATEGORY_FAN:              *n = (int)k_nelem(k_keys_fan);        return k_keys_fan;
    case REMOTE_CATEGORY_PROJECTOR:        *n = (int)k_nelem(k_keys_projector);  return k_keys_projector;
    case REMOTE_CATEGORY_STEREO:           *n = (int)k_nelem(k_keys_stereo);     return k_keys_stereo;
    case REMOTE_CATEGORY_LIGHT:            *n = (int)k_nelem(k_keys_light);      return k_keys_light;
    case REMOTE_CATEGORY_BSTB:             *n = (int)k_nelem(k_keys_bstb);       return k_keys_bstb;
    case REMOTE_CATEGORY_CLEANING_ROBOT:   *n = (int)k_nelem(k_keys_cleanrobot); return k_keys_cleanrobot;
    case REMOTE_CATEGORY_AREMOTE_CLEANER:  *n = (int)k_nelem(k_keys_aircleaner); return k_keys_aircleaner;
    case REMOTE_CATEGORY_DYSON:            *n = (int)k_nelem(k_keys_dyson);      return k_keys_dyson;
    default: return NULL;
  }
}

int pr_key_count(int cat)
{
  int n = 0;
  return key_table(cat, &n) ? n : 0;
}

const char *pr_key_name(int cat, int k)
{
  int n = 0;
  const IrxKey *t = key_table(cat, &n);
  if (!t || k < 0 || k >= n) return "";
  return t[k].label;
}

/* ---- open/decode/close per send, serialised ---- */

/* Decode into us; on an even count (a trailing space in the irext output) drop it — the
   PianoIR transfer's zero-padded idle tail already gives it, and the odd-count rule holds.
   Returns the wire entry count, 0 on decode failure, negative errno-style otherwise. */
static int irx_decode(const PrRec *r, unsigned char key, t_remote_ac_status *ac,
                      uint32_t *us, char *err, size_t cap)
{
  if (!r || r->kind != 1u) {
    if (err && cap) snprintf(err, cap, "记录不是 irext 二进制");
    return -EINVAL;
  }
  if (r->len > 0xffffu) {
    if (err && cap) snprintf(err, cap, "irext 二进制过大");
    return -EINVAL;
  }
  const unsigned char *blob = pr_irext_blob(r);
  if (!blob) {
    if (err && cap) snprintf(err, cap, "引擎尚未加载");
    return -EINVAL;
  }

  pthread_mutex_lock(&g_irx_lock);
  INT8 open_r = ir_binary_open(r->cat, r->sub, (UINT8 *)blob, (UINT16)r->len);
  UINT16 n = 0;
  if (open_r == IR_DECODE_SUCCEEDED) {
    memset(g_ud, 0, sizeof(g_ud));
    n = ir_decode((UINT8)key, g_ud, ac);
    ir_close();
  }
  pthread_mutex_unlock(&g_irx_lock);

  if (open_r != IR_DECODE_SUCCEEDED) {
    if (err && cap) snprintf(err, cap, "irext 二进制无法解析");
    return -EIO;
  }
  if (n == 0u) {
    if (err && cap) snprintf(err, cap, "该按键在此遥控器上没有编码");
    return 0;
  }
  if ((n & 1u) == 0u) n--;                                  /* drop the trailing space */
  for (UINT16 i = 0; i < n; i++) us[i] = (uint32_t)g_ud[i];
  return (int)n;
}

int pr_send_irx_key(int cat, int b, int m, int key, char *err, size_t cap)
{
  const PrRec *r = pr_find_model(cat, b, m);
  if (!r) {
    if (err && cap) snprintf(err, cap, "找不到该遥控器");
    return -ENOENT;
  }
  if (r->kind != 1u) {
    if (err && cap) snprintf(err, cap, "flipper 记录请用 pr_send_cmd");
    return -EINVAL;
  }
  uint32_t us[PR_MAX_ENTRIES];
  int n = irx_decode(r, (unsigned char)key, NULL, us, err, cap);
  if (n <= 0) return n < 0 ? n : -ENODATA;
  return pr_tx_send(us, (uint32_t)n, 0u, 0u, err, cap);    /* driver defaults 38 kHz / 40 % */
}

int pr_send_ac(int cat, int b, int m, const PrAcState *st, int function, char *err, size_t cap)
{
  const PrRec *r = pr_find_model(cat, b, m);
  if (!r) {
    if (err && cap) snprintf(err, cap, "找不到该遥控器");
    return -ENOENT;
  }
  if (r->kind != 1u || r->cat != REMOTE_CATEGORY_AC) {
    if (err && cap) snprintf(err, cap, "记录不是空调 irext 二进制");
    return -EINVAL;
  }
  int key = ac_function_key(function);
  if (key < 0) {
    if (err && cap) snprintf(err, cap, "function 不合法");
    return -EINVAL;
  }
  if (!st) {
    if (err && cap) snprintf(err, cap, "状态为空");
    return -EINVAL;
  }
  t_remote_ac_status ac;
  map_ac(st, &ac);
  uint32_t us[PR_MAX_ENTRIES];
  int n = irx_decode(r, (unsigned char)key, &ac, us, err, cap);
  if (n <= 0) return n < 0 ? n : -ENODATA;
  return pr_tx_send(us, (uint32_t)n, 0u, 0u, err, cap);     /* driver defaults 38 kHz / 40 % */
}

int pr_ac_probe(int cat, int b, int m, int mode, int *tmin, int *tmax, unsigned *mode_mask,
                unsigned *fan_mask, unsigned *swing_mask)
{
  const PrRec *r = pr_find_model(cat, b, m);
  if (!r) return -ENOENT;
  if (r->kind != 1u || r->cat != REMOTE_CATEGORY_AC) return -EINVAL;
  if (mode < AC_MODE_COOL || mode > AC_MODE_DRY) return -EINVAL;

  const unsigned char *blob = pr_irext_blob(r);
  if (!blob) return -EINVAL;
  if (r->len > 0xffffu) return -EINVAL;

  pthread_mutex_lock(&g_irx_lock);
  INT8 open_r = ir_binary_open(r->cat, r->sub, (UINT8 *)blob, (UINT16)r->len);
  int ret = -EIO;
  if (open_r == IR_DECODE_SUCCEEDED) {
    UINT8 sm = 0, ws = 0, sw = 0;
    INT8 lo = -1, hi = -1;
    if (get_supported_mode(&sm) == IR_DECODE_SUCCEEDED &&
        get_temperature_range((UINT8)mode, &lo, &hi) == IR_DECODE_SUCCEEDED &&
        get_supported_wind_speed((UINT8)mode, &ws) == IR_DECODE_SUCCEEDED &&
        get_supported_swing((UINT8)mode, &sw) == IR_DECODE_SUCCEEDED) {
      if (tmin) *tmin = (int)lo;
      if (tmax) *tmax = (int)hi;
      if (mode_mask) *mode_mask = sm & 0x1fu;
      if (fan_mask) *fan_mask = ws & 0x0fu;
      if (swing_mask) *swing_mask = sw & 0x03u;
      ret = 0;
    }
    ir_close();
  }
  pthread_mutex_unlock(&g_irx_lock);
  return ret;
}
