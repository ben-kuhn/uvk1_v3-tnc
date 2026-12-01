/* Built-in KISS TNC: resident app_api_t for the proven overlay TNC code.
 *
 * The demodulator/modulator/KISS app (apps/kisstnc/kisstnc_app.c) needs no
 * change: it talks to the radio only through app_api_t.  The overlay loader
 * implemented that table on top of the firmware for a 4 KiB blob; here the
 * same calls go straight to the firmware, so the app runs from flash with the
 * normal stack and a much larger KISS receive ring.
 */
#include <string.h>
#include "tnc.h"
#include "apps/app_api.h"
#include "driver/st7565.h"
#include "driver/keyboard.h"
#include "driver/system.h"
#include "driver/backlight.h"
#include "driver/bk4819.h"
#include "driver/bk4819-regs.h"
#include "driver/vcp.h"
#include "app/uart.h"
#include "scheduler.h"
#include "radio.h"
#include "audio.h"
#include "helper/battery.h"
#include "frequencies.h"
#include "settings.h"
#include "misc.h"
#include "ui/helper.h"
#include "ui/ui.h"
#include "ui/battery.h"
#include "bitmaps.h"
#include "driver/py25q16.h"

extern void app_main(const app_api_t *api);

extern const uint8_t tnc_assets[];
extern const uint16_t tnc_assets_len;

#define TNC_RX_MASK ((uint16_t)(VCP_RX_BUF_SIZE - 1u))

_Static_assert((VCP_RX_BUF_SIZE & (VCP_RX_BUF_SIZE - 1u)) == 0u,
               "the KISS ring size must be a power of two");

/* ---- serial: the USB VCP port, owned by the app while it runs ---- */
static bool     s_claimed;
static uint32_t s_read_total;
static uint8_t  s_evt;

static void s_flush(void)
{
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    VCP_ReadIndex    = (uint16_t)(VCP_RxBufPointer & TNC_RX_MASK);
    s_read_total     = cdc_acm_rx_total;
    __set_PRIMASK(primask);
}

static bool s_claim(uint8_t port)
{
    if (port != APP_SERIAL_USB)
        return false;
    if (!s_claimed) {
        s_claimed = true;
        s_evt = 0;
        s_flush();
    }
    return true;
}

static uint16_t s_read(uint8_t port, void *buf, uint16_t len)
{
    if (!s_claim(port))
        return 0;
    if (cdc_acm_rx_total - s_read_total >= sizeof(VCP_RxBuf)) {
        s_flush();
        s_evt |= APP_SERIAL_LOST;
    }
    const uint16_t w = (uint16_t)(VCP_RxBufPointer & TNC_RX_MASK);
    __COMPILER_BARRIER();                 /* ISR-filled ring: read after w */
    uint16_t r = (uint16_t)(VCP_ReadIndex & TNC_RX_MASK);
    uint8_t *p = buf;
    uint16_t n = 0;
    while (n < len && r != w) {
        p[n++] = VCP_RxBuf[r];
        r = (uint16_t)((r + 1u) & TNC_RX_MASK);
    }
    VCP_ReadIndex = r;
    s_read_total += n;
    return n;
}

static bool s_write(uint8_t port, const void *buf, uint16_t len)
{
    if (!s_claim(port) || !dtr_enable)
        return false;
    if (!len)
        return true;
    cdc_acm_data_send_with_dtr(buf, len);
    if (!dtr_enable) {                    /* the host went away */
        s_evt |= APP_SERIAL_TIMEOUT;
        return false;
    }
    return true;
}

static uint8_t s_ctl(uint8_t port, uint32_t baud)
{
    (void)baud;
    if (!s_claim(port))
        return 0;
    uint8_t st = APP_SERIAL_OK | s_evt;
    s_evt = 0;
    if (dtr_enable)
        st |= APP_SERIAL_HOST;
    static uint8_t last_enum;
    const uint8_t c = cdc_acm_config_count;
    if (c != last_enum) {
        last_enum = c;
        st |= APP_SERIAL_ENUM;
    }
    return st;
}

/* ---- time, random, config, assets ---- */
static uint32_t s_ticks(void) { return SCHEDULER_GetTick10ms() * 10u; }

static uint32_t s_rng = 0x2545F491u;
static uint32_t s_rand(void)
{
    uint32_t x = s_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return s_rng = x;
}

static uint8_t s_cfg[2];                  /* speaker, magic: session-lived */

static void s_cfg_load(uint8_t *buf, uint8_t len)
{
    for (uint8_t i = 0; i < len && i < sizeof s_cfg; i++)
        buf[i] = s_cfg[i];
}

static void s_cfg_save(const uint8_t *buf, uint8_t len)
{
    for (uint8_t i = 0; i < len && i < sizeof s_cfg; i++)
        s_cfg[i] = buf[i];
}

static uint32_t s_rx_freq(void) { return gRxVfo->pRX->Frequency; }

static int16_t s_rssi(void) { return (int16_t)(BK4819_GetRSSI_dBm() + dBmCorrTable[gRxVfo->Band]); }

static void s_battery_icon(void)
{
    UI_DrawBattery(gStatusLine + (LCD_WIDTH - (uint8_t)sizeof(BITMAP_BatteryLevel1)),
                   gBatteryDisplayLevel, (uint8_t)gLowBatteryBlink);
}

static void s_boot_callsign(char *buf, uint8_t len)
{
    char raw[12]; uint8_t n = 0;
    PY25Q16_ReadBuffer(SETTINGS_BOOT_MESSAGE_LINE1_ADDR, raw, sizeof(raw));
    for (uint8_t i = 0; i < sizeof(raw) && (uint8_t)(n + 1) < len; i++) {
        char c = raw[i];
        if (c == '\0' || (uint8_t)c == 0xFFu) break;
        if (c >= 'a' && c <= 'z') c -= 32;
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/') buf[n++] = c;
    }
    buf[n] = '\0';
}

static uint16_t s_asset(uint16_t off, void *buf, uint16_t len)
{
    if (off >= tnc_assets_len)
        return 0;
    if (len > (uint16_t)(tnc_assets_len - off))
        len = (uint16_t)(tnc_assets_len - off);
    memcpy(buf, tnc_assets + off, len);
    return len;
}

/* ---- radio ---- */
static uint8_t s_key(void) { return (uint8_t)KEYBOARD_GetKey(); }

static void s_bk_write(uint8_t reg, uint16_t v)
{
    BK4819_WriteRegister((BK4819_REGISTER_t)reg, v);
}

static void s_set_af(uint8_t mode) { BK4819_SetAF((BK4819_AF_Type_t)mode); }

static void s_audio_path(bool on)
{
    if (on) AUDIO_AudioPathOn();
    else    AUDIO_AudioPathOff();
}

static uint8_t s_tx_state(void)
{
    if (TX_freq_check(gTxVfo->pTX->Frequency) != 0 && gTxVfo->TX_LOCK)
        return 1;                          /* TX disabled on this VFO */
    if (gBatteryDisplayLevel == 0)
        return 2;                          /* battery low */
    if (gBatteryDisplayLevel > 6)
        return 3;                          /* voltage high (charging at full) */
    if (gTxVfo->Modulation != MODULATION_FM)
        return 1;
    return 0;
}

static void s_tx_tone(uint16_t hz) { BK4819_TransmitTone(false, hz); }
static void s_tx_mute(bool on)
{
    if (on) BK4819_EnterTxMute();
    else    BK4819_ExitTxMute();
}
static void s_tx_end(void)
{
    BK4819_ToggleGpioOut(BK4819_GPIO1_PIN29_PA_ENABLE, false);
    RADIO_SetupRegisters(true);
}

static const app_api_t tnc_api = {
    .abi_major        = APP_ABI_MAJOR,
    .api_level        = APP_API_LEVEL,
    .api_size         = sizeof(app_api_t),
    .fb               = gFrameBuffer,
    .display_clear    = UI_DisplayClear,
    .status_clear     = UI_StatusClear,
    .print_normal     = UI_PrintStringSmallNormal,
    .print_inverse    = GUI_DisplaySmallestInverse,
    .blit_full        = ST7565_BlitFullScreen,
    .blit_status      = ST7565_BlitStatusLine,
    .get_key          = s_key,
    .delay_ms         = SYSTEM_DelayMs,
    .bk_write         = s_bk_write,
    .set_af           = s_set_af,
    .audio_path       = s_audio_path,
    .rx_freq          = s_rx_freq,
    .rssi_dbm         = s_rssi,
    .draw_battery     = s_battery_icon,
    .boot_callsign    = s_boot_callsign,
    .cfg_load         = s_cfg_load,
    .cfg_save         = s_cfg_save,
    .backlight_on     = BACKLIGHT_TurnOn,
    .backlight_update = BACKLIGHT_Update,
    .status_line      = gStatusLine,
    .tx_state         = s_tx_state,
    .tx_set_params    = RADIO_SetTxParameters,
    .tx_tone          = s_tx_tone,
    .tx_mute          = s_tx_mute,
    .tx_end           = s_tx_end,
    .ticks_ms         = s_ticks,
    .rand32           = s_rand,
    .asset_read       = s_asset,
    .serial_read      = s_read,
    .serial_write     = s_write,
    .serial_ctl       = s_ctl,
};

void APP_RunKissTnc(void)
{
    BACKLIGHT_UpdateTickless();
    BACKLIGHT_TurnOn();

    const uint8_t saved_rx_vfo = gEeprom.RX_VFO;
    VFO_Info_t *const saved_rx  = gRxVfo;
    VFO_Info_t *const saved_tx  = gTxVfo;
    VFO_Info_t *const saved_cur = gCurrentVfo;

    gEeprom.RX_VFO = gEeprom.TX_VFO;
    gRxVfo = gTxVfo;
    gCurrentVfo = gTxVfo;
    RADIO_SetupRegisters(true);

    s_claimed = false;
    (void)KEYBOARD_GetKey();              /* absorb the key that launched us */

    app_main(&tnc_api);

    /* The app owned the keyboard and consumed the F key's release, so the
     * main loop's GENERIC_Key_F() never toggled the function latch off.
     * Without this, F+ shortcuts stay latched dead until a power cycle. */
    gWasFKeyPressed = false;
    gKeyInputCountdown = 0;
    gUpdateDisplay = true;

    /* Drop whatever the app left unread so the command parser cannot see KISS
     * fragments, then hand the radio back exactly as it was. */
    s_flush();
    gEeprom.RX_VFO = saved_rx_vfo;
    gRxVfo = saved_rx;
    gTxVfo = saved_tx;
    gCurrentVfo = saved_cur;
    RADIO_SetupRegisters(true);
    gRequestDisplayScreen = DISPLAY_MAIN;
}
