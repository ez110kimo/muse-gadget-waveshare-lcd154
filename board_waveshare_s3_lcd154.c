/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Waveshare ESP32-S3-Touch-LCD-1.54 (touch): square 240 px ST7789 SPI panel
 * with CST816 touch, ES8311 speaker DAC + ES7210 mic ADC, no PMU. Ported
 * from the 1.85C board (same codecs/touch); pins from Waveshare docs and
 * community hardware references, verified 2026-12-24. BOOT (GPIO0) is the
 * talk button; holding a finger on the face tile also talks. GPIO2 is the
 * battery power latch (hold high), GPIO3 charge status, GPIO1 battery ADC.
 */
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "es8311_codec.h"
#include "es7210_adc.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_lcd_touch_read.h"
#include "muse_ui.h"
#include "muse_input.h"
#include "muse_touch.h"
#include "muse_lcd_bands.h"
#include "muse_mem.h"

#include "esp_lcd_touch_cst816s.h"
#include "muse_lvgl_hold.h"

static const char *TAG = "board";

/* Pins (Waveshare docs / community hardware reference). */
#define LCD_SCLK GPIO_NUM_38
#define LCD_MOSI GPIO_NUM_39
#define LCD_CS GPIO_NUM_21
#define LCD_DC GPIO_NUM_45
#define LCD_RST GPIO_NUM_40
#define LCD_BL GPIO_NUM_46
#define LCD_RES 240

#define I2C_SDA GPIO_NUM_42
#define I2C_SCL GPIO_NUM_41
#define TOUCH_INT GPIO_NUM_48
#define TOUCH_RST GPIO_NUM_47

#define I2S_MCLK GPIO_NUM_8
#define I2S_BCLK GPIO_NUM_9
#define I2S_WS GPIO_NUM_10
#define I2S_DOUT GPIO_NUM_12   /* to the ES8311 DAC */
#define I2S_DIN GPIO_NUM_11    /* from the ES7210 */
#define PA_EN GPIO_NUM_7

#define BATT_ADC ADC_CHANNEL_0  /* GPIO1 */
#define BATT_EN GPIO_NUM_2      /* power latch, hold high */
#define CHG_STAT GPIO_NUM_3

#define DRAW_BUF_LINES 48      /* five bands to the screen (muse_lcd_bands.h) */
#define LCD_CHUNK_BYTES (LCD_RES * 8 * 2)

static i2c_master_bus_handle_t s_i2c;
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_touch_handle_t s_tp;
static lv_indev_t *s_touch_indev;
static muse_gpio_button_t s_boot;
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali = NULL;


/*
 * Spoken replies (muse_tts.h): the SDK ships no TTS provider, so without one
 * replies are captions paced in silence (peak 0 PCM by design). This provider
 * fetches MP3 on its own task and hands it to the session's MP3 decoder
 * through a PSRAM ring buffer. Primary: EdgeTTS on the Mac Studio
 * (zh-TW-HsiaoChenNeural, rate +25% pitch-unchanged, http://10.210.240.70:8765).
 * Fallback: Google Translate TTS (zh-TW) when the Mac is unreachable --
 * e.g. the board is on a phone hotspot at home while the Mac is at the
 * office (different networks; Tailscale on the board is not available).
 * Playback is 1.0x now that EdgeTTS carries the +25% rate server-side.
 *
 * Memory: internal RAM is nearly full before this provider exists (Wi-Fi,
 * tunnel, I2S DMA), so nothing here may live in it. The ring, every scratch
 * buffer (EXT_RAM_BSS_ATTR), the semaphores and the task stack are all
 * PSRAM; only the task TCB (~100 B, always internal) is spent. The first
 * version kept ~15 KB of static buffers plus an 8 KB internal stack and
 * boot died with 2 KB of internal heap left (I2S DMA and task creation
 * failing, "Can't reach Muse").
 */
#include <string.h>
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "freertos/semphr.h"
#include "muse_tts.h"

#ifndef EXT_RAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR   /* no PSRAM BSS segment: buffers fall back internal */
#endif

/* 64 KB of MP3 is roughly 8-16 s of speech at the endpoint's bitrate; the
 * producer blocks when full, so a bigger ring only wastes PSRAM. */
#define TTS_RING_BYTES (64 * 1024)
#define TTS_TEXT_MAX 4096
#define TTS_CHUNK_CHARS 90
#define TTS_PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static uint8_t *s_tts_ring;
static size_t s_tts_head, s_tts_tail;   /* head: read, tail: write */
static SemaphoreHandle_t s_tts_lock;
static SemaphoreHandle_t s_tts_wake;
static volatile muse_tts_state_t s_tts_state = MUSE_TTS_IDLE;
static volatile uint32_t s_tts_gen;
static EXT_RAM_BSS_ATTR char s_tts_text[TTS_TEXT_MAX];

static size_t tts_ring_used(void)
{
    return (s_tts_tail + TTS_RING_BYTES - s_tts_head) % TTS_RING_BYTES;
}

/* Producer: appends, waiting for room; false if the request was superseded. */
static bool tts_ring_write(const uint8_t *data, size_t len, uint32_t gen)
{
    while (len) {
        if (gen != s_tts_gen) {
            return false;
        }
        xSemaphoreTake(s_tts_lock, portMAX_DELAY);
        size_t free_ = TTS_RING_BYTES - 1 - tts_ring_used();
        size_t n = len < free_ ? len : free_;
        if (n > TTS_RING_BYTES - s_tts_tail) {
            n = TTS_RING_BYTES - s_tts_tail;
        }
        if (n) {
            memcpy(s_tts_ring + s_tts_tail, data, n);
            s_tts_tail = (s_tts_tail + n) % TTS_RING_BYTES;
            data += n;
            len -= n;
        }
        xSemaphoreGive(s_tts_lock);
        if (len) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    return true;
}

static size_t tts_read(uint8_t *buf, size_t len)
{
    if (!s_tts_ring) {
        return 0;
    }
    xSemaphoreTake(s_tts_lock, portMAX_DELAY);
    size_t used = tts_ring_used();
    size_t n = len < used ? len : used;
    if (n > TTS_RING_BYTES - s_tts_head) {
        n = TTS_RING_BYTES - s_tts_head;
    }
    if (n) {
        memcpy(buf, s_tts_ring + s_tts_head, n);
        s_tts_head = (s_tts_head + n) % TTS_RING_BYTES;
    }
    xSemaphoreGive(s_tts_lock);
    return n;
}

static muse_tts_state_t tts_state(void)
{
    return s_tts_state;
}

static void tts_cancel(void)
{
    s_tts_gen++;
    s_tts_state = MUSE_TTS_IDLE;
}

static bool tts_start(const char *text)
{
    if (!s_tts_ring || !text || !text[0]) {
        return false;
    }
    xSemaphoreTake(s_tts_lock, portMAX_DELAY);
    strlcpy(s_tts_text, text, sizeof(s_tts_text));
    s_tts_head = s_tts_tail = 0;
    s_tts_gen++;
    s_tts_state = MUSE_TTS_RUNNING;
    xSemaphoreGive(s_tts_lock);
    xSemaphoreGive(s_tts_wake);
    return true;
}

/* Next segment of `p`: up to TTS_CHUNK_CHARS UTF-8 chars, breaking early at
 * sentence punctuation. Copies it (markdown marks dropped) into `out` and
 * returns the position after it, or NULL at the end. */
static const char *tts_segment(const char *p, char *out, size_t out_size)
{
    size_t o = 0;
    int chars = 0;
    while (*p && chars < TTS_CHUNK_CHARS) {
        unsigned char c = (unsigned char)*p;
        int clen = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        bool punct = strchr("\xe3\x80\x82\xef\xbc\x81\xef\xbc\x9f\xef\xbc\x9b", c) != NULL ||
                     (clen == 1 && strchr("!?;\n", c) != NULL);
        if (clen == 1 && strchr("*#`~|<>", c)) {
            p++;
            continue;
        }
        if (o + clen + 1 > out_size) {
            break;
        }
        memcpy(out + o, p, clen);
        o += clen;
        p += clen;
        chars++;
        if (punct && chars >= 30) {
            break;
        }
    }
    out[o] = '\0';
    return *p ? p : NULL;
}

static bool tts_fetch_url(const char *base, const char *seg, uint32_t gen,
                          size_t *got, int timeout_ms)
{
    /* URL-encode the segment into the query. */
    EXT_RAM_BSS_ATTR static char url[1024 + TTS_CHUNK_CHARS * 12];
    int o = snprintf(url, sizeof(url), "%s", base);
    for (const unsigned char *p = (const unsigned char *)seg; *p && o + 4 < (int)sizeof(url); p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
            (*p >= '0' && *p <= '9') || strchr("-_.~", *p)) {
            url[o++] = (char)*p;
        } else {
            o += snprintf(url + o, sizeof(url) - o, "%%%02X", *p);
        }
    }
    url[o] = '\0';

    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "Mozilla/5.0",
        .timeout_ms = timeout_ms,
        /* > CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL (4 KB), so the client's
         * receive buffer is allocated from PSRAM, not internal RAM. */
        .buffer_size = 8192,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) {
        return false;
    }
    bool ok = false;
    if (esp_http_client_open(http, 0) == ESP_OK) {
        esp_http_client_fetch_headers(http);
        if (esp_http_client_get_status_code(http) == 200) {
            EXT_RAM_BSS_ATTR static uint8_t buf[4096];
            int n;
            ok = true;
            while ((n = esp_http_client_read(http, (char *)buf, sizeof(buf))) > 0) {
                *got += n;
                if (!tts_ring_write(buf, n, gen)) {
                    ok = false;
                    break;
                }
            }
            if (n < 0) {
                ok = false;
            }
        } else {
            ESP_LOGW(TAG, "tts: HTTP %d", esp_http_client_get_status_code(http));
        }
    }
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    return ok;
}

/* Mac EdgeTTS (HsiaoChen) first; Google Translate TTS as fallback when the
 * Mac is on another network (board on home hotspot, Mac at the office). */
static bool tts_fetch_segment(const char *seg, uint32_t gen, size_t *got)
{
    size_t before = *got;
    if (tts_fetch_url("http://10.210.240.70:8765/tts?text=", seg, gen, got,
                      4000) && *got > before) {
        return true;
    }
    if (gen != s_tts_gen) {
        return false;
    }
    ESP_LOGW(TAG, "tts: Mac EdgeTTS unreachable, Google fallback");
    return tts_fetch_url(
        "https://translate.google.com/translate_tts?ie=UTF-8&client=tw-ob&tl=zh-TW&q=",
        seg, gen, got, 15000);
}

static void tts_task(void *arg)
{
    (void)arg;
    EXT_RAM_BSS_ATTR static char text[TTS_TEXT_MAX];
    EXT_RAM_BSS_ATTR static char seg[TTS_CHUNK_CHARS * 4 + 1];
    for (;;) {
        xSemaphoreTake(s_tts_wake, portMAX_DELAY);
        uint32_t gen = s_tts_gen;
        xSemaphoreTake(s_tts_lock, portMAX_DELAY);
        strlcpy(text, s_tts_text, sizeof(text));
        xSemaphoreGive(s_tts_lock);
        size_t got = 0;
        bool ok = true;
        const char *p = text;
        while (p && gen == s_tts_gen) {
            p = tts_segment(p, seg, sizeof(seg));
            if (!seg[0]) {
                continue;
            }
            if (!tts_fetch_segment(seg, gen, &got)) {
                ok = false;
                break;
            }
        }
        if (gen == s_tts_gen) {
            s_tts_state = (ok || got) ? MUSE_TTS_DONE : MUSE_TTS_FAILED;
            ESP_LOGI(TAG, "tts: %u bytes MP3, %s", (unsigned)got, ok ? "done" : "partial/failed");
        }
    }
}

static const muse_tts_provider_t s_tts_provider = {
    .start = tts_start, .read = tts_read, .state = tts_state, .cancel = tts_cancel,
};

static void tts_provider_init(void)
{
    s_tts_ring = heap_caps_malloc(TTS_RING_BYTES, TTS_PSRAM_CAPS);
    s_tts_lock = xSemaphoreCreateMutexWithCaps(TTS_PSRAM_CAPS);
    s_tts_wake = xSemaphoreCreateBinaryWithCaps(TTS_PSRAM_CAPS);
    if (!s_tts_ring || !s_tts_lock || !s_tts_wake ||
        xTaskCreateWithCaps(tts_task, "tts_gtts", 8192, NULL, 3, NULL,
                            TTS_PSRAM_CAPS) != pdPASS) {
        ESP_LOGW(TAG, "tts provider unavailable; replies stay silent captions");
        return;
    }
    muse_tts_set_provider(&s_tts_provider);
    ESP_LOGI(TAG, "tts provider registered (Mac EdgeTTS HsiaoChen + Google fallback), "
                  "internal free %u, largest DMA block %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                        MALLOC_CAP_DMA));
}

static esp_err_t init(void)
{
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_i2c), TAG, "i2c");

    /* Battery power latch: hold GPIO2 high so the board stays on battery. */
    const gpio_config_t latch = {
        .pin_bit_mask = 1ULL << BATT_EN,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&latch), TAG, "batt latch cfg");
    ESP_RETURN_ON_ERROR(gpio_set_level(BATT_EN, 1), TAG, "batt latch on");
    const gpio_config_t chg = {
        .pin_bit_mask = 1ULL << CHG_STAT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&chg), TAG, "chg stat cfg");

    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, GPIO_NUM_0), TAG, "boot button");

    const gpio_config_t pa = {
        .pin_bit_mask = 1ULL << PA_EN,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&pa), TAG, "pa en");
    ESP_RETURN_ON_ERROR(gpio_set_level(PA_EN, 1), TAG, "pa on");

    const adc_oneshot_unit_init_cfg_t adc_cfg = { .unit_id = ADC_UNIT_1 };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&adc_cfg, &s_adc), TAG, "adc");
    const adc_oneshot_chan_cfg_t ch_cfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, BATT_ADC, &ch_cfg), TAG, "adc channel");
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = BATT_ADC,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "adc calibration unavailable; battery mV is uncalibrated");
    }
#endif
    /* Last, and all-PSRAM (see above): spoken replies must never compete
     * with the board's own internal-RAM needs at boot. */
    tts_provider_init();
    return ESP_OK;
}

/* muse_lcd_bands_register takes over the panel IO's color-done callback and,
 * with the bands, needs the bus set up on the same core as the UI task. */
static lv_display_t *display_start(lv_indev_t **touch)
{
    const ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 20000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t bl_ch = {
        .gpio_num = LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
    };
    if (ledc_timer_config(&bl_timer) != ESP_OK || ledc_channel_config(&bl_ch) != ESP_OK) {
        ESP_LOGE(TAG, "backlight pwm");
        return NULL;
    }

    const spi_bus_config_t bus = {
        .sclk_io_num = LCD_SCLK,
        .mosi_io_num = LCD_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_CHUNK_BYTES,
    };
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        ESP_LOGE(TAG, "spi bus");
        return NULL;
    }
    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = LCD_CS,
        .dc_gpio_num = LCD_DC,
        .spi_mode = 0,
        .pclk_hz = 40 * 1000 * 1000,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    if (esp_lcd_new_panel_io_spi(SPI2_HOST, &io_cfg, &s_io) != ESP_OK) {
        ESP_LOGE(TAG, "panel io");
        return NULL;
    }
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    if (esp_lcd_new_panel_st7789(s_io, &panel_cfg, &s_panel) != ESP_OK) {
        ESP_LOGE(TAG, "st7789");
        return NULL;
    }
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, true);   /* ST7789 modules are usually inverted */
    esp_lcd_panel_disp_on_off(s_panel, true);

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = s_panel,
        .panel_io = s_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = LCD_RES,
            .ver_res = LCD_RES,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = muse_lcd_bands_register(disp_cfg, DRAW_BUF_LINES, LCD_CHUNK_BYTES);
    if (!disp) {
        return NULL;
    }

    esp_lcd_panel_io_handle_t tp_io;
    const esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG();
    if (esp_lcd_new_panel_io_i2c(s_i2c, &tp_io_cfg, &tp_io) != ESP_OK) {
        ESP_LOGE(TAG, "touch io");
        return NULL;
    }
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = LCD_RES,
        .y_max = LCD_RES,
        .rst_gpio_num = TOUCH_RST,
        .int_gpio_num = TOUCH_INT,
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
    };
    if (esp_lcd_touch_new_i2c_cst816s(tp_io, &tp_cfg, &s_tp) != ESP_OK) {
        ESP_LOGE(TAG, "cst816");
        return NULL;
    }
    esp_lv_adapter_touch_config_t tp_lvgl_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_tp);
    tp_lvgl_cfg.callbacks.custom_touch_read = muse_lcd_touch_read;   /* a failed read is no lift */
    *touch = esp_lv_adapter_register_touch(&tp_lvgl_cfg);
    if (!*touch || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    s_touch_indev = *touch;
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void set_brightness(int pct)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, pct * 1023 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void panel_sleep(bool sleep)
{
    esp_lcd_panel_disp_sleep(s_panel, sleep);   /* SLPIN/SLPOUT; GRAM is kept */
    vTaskDelay(pdMS_TO_TICKS(120));             /* settle before the next command */
}

static void display_pause(bool pause)
{
    if (pause) {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, true);   /* bounded, shared with video */
    } else {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, false);
    }
}

/*
 * ES8311 @ 0x18 for speaker (DAC) + ES7210 @ 0x40 for mic (ADC), same
 * codec pair as the 1.85C. I2S_NUM_1, MCLK=8, BCLK=9, WS=10, DOUT=12
 * (to ES8311), DIN=11 (from ES7210), PA enable GPIO7.
 * NOTE: audio_codec_new_i2c_ctrl expects the 8-bit shifted address, so use
 * ES7210_CODEC_DEFAULT_ADDR (0x80), NOT literal 0x40.
 */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s chan");
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_MCLK,
            .bclk = I2S_BCLK,
            .ws = I2S_WS,
            .dout = I2S_DOUT,
            .din = I2S_DIN,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), TAG, "i2s tx");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), TAG, "i2s rx");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "i2s tx on");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "i2s rx on");

    const audio_codec_data_if_t *spk_data = audio_codec_new_i2s_data(&(audio_codec_i2s_cfg_t){
        .port = I2S_NUM_1, .rx_handle = NULL, .tx_handle = tx });
    ESP_RETURN_ON_FALSE(spk_data, ESP_ERR_NO_MEM, TAG, "spk data if");
    const audio_codec_ctrl_if_t *spk_ctrl = audio_codec_new_i2c_ctrl(&(audio_codec_i2c_cfg_t){
        .port = I2C_NUM_0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c });
    const audio_codec_gpio_if_t *spk_gpio = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(spk_ctrl && spk_gpio, ESP_ERR_NO_MEM, TAG, "spk ctrl");
    const audio_codec_if_t *spk_codec = es8311_codec_new(&(es8311_codec_cfg_t){
        .ctrl_if = spk_ctrl,
        .gpio_if = spk_gpio,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = PA_EN,
        .pa_reverted = false,   /* NS4150B CTRL high = on (Waveshare/tamacube) */
        .use_mclk = true,   /* xiaozhi 1.54 board: ES8311 clocked from MCLK; false = silent DAC */
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3, .pa_gain = -12.0 }, /* +12 dB makeup: UI chirp audible but reply PCM silent at vol 78 */
    });
    ESP_RETURN_ON_FALSE(spk_codec, ESP_FAIL, TAG, "ES8311 not responding");
    *spk = esp_codec_dev_new(&(esp_codec_dev_cfg_t){
        .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = spk_codec, .data_if = spk_data });
    ESP_RETURN_ON_FALSE(*spk, ESP_FAIL, TAG, "spk dev");

    const audio_codec_data_if_t *mic_data = audio_codec_new_i2s_data(&(audio_codec_i2s_cfg_t){
        .port = I2S_NUM_1, .rx_handle = rx, .tx_handle = NULL });
    ESP_RETURN_ON_FALSE(mic_data, ESP_ERR_NO_MEM, TAG, "mic data if");
    const audio_codec_ctrl_if_t *mic_ctrl = audio_codec_new_i2c_ctrl(&(audio_codec_i2c_cfg_t){
        .port = I2C_NUM_0, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c });
    ESP_RETURN_ON_FALSE(mic_ctrl, ESP_ERR_NO_MEM, TAG, "mic ctrl");
    const audio_codec_if_t *mic_codec = es7210_codec_new(&(es7210_codec_cfg_t){
        .ctrl_if = mic_ctrl,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
    });
    ESP_RETURN_ON_FALSE(mic_codec, ESP_FAIL, TAG, "ES7210 not responding");
    *mic = esp_codec_dev_new(&(esp_codec_dev_cfg_t){
        .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = mic_codec, .data_if = mic_data });
    ESP_RETURN_ON_FALSE(*mic, ESP_FAIL, TAG, "mic dev");

    ESP_LOGI(TAG, "audio: ES8311 (spk) + ES7210 (mic) on I2S1");
    return ESP_OK;
}

/* Hold-to-talk on the face tile: a finger held on the avatar for
 * TOUCH_HOLD_MS acts as the talk button. Taps and touches on other tiles
 * (e.g. settings) or on a card over the face never trigger talk. Touch
 * state comes from LVGL's input device, which owns the CST816 driver
 * handle; reading the driver here would race LVGL's own reads. */
#define TOUCH_HOLD_MS 500

static unsigned poll_buttons(void)
{
    unsigned boot = muse_gpio_button_poll(&s_boot), ev = 0, face = 0;

    static bool tp_down = false;          /* finger currently on screen */
    static bool tp_talking = false;       /* hold threshold reached */
    static TickType_t tp_press_tick = 0;  /* when the current press began */
    static bool tp_on_face = false;       /* press started on the face tile */
    static bool tp_real = false;          /* every read of this touch so far was the panel's (muse_touch_real) */
    static bool tp_own = false;           /* the talk it started is the gadget's own (a finger), not injected */

    bool pressed = false;
    if (s_touch_indev) {
        pressed = (lv_indev_get_state(s_touch_indev) == LV_INDEV_STATE_PRESSED);
    }

    if (pressed && !tp_down) {
        /* New press: only a hold that starts on the face tile can talk. */
        tp_down = true;
        tp_on_face = muse_ui_face_active();
        tp_press_tick = xTaskGetTickCount();
        muse_input_touch_down();   /* a hold it reports later went down here */
        tp_talking = false;
        tp_real = muse_touch_real();
    } else if (!pressed && tp_down) {
        /* Release: end the talk if one started. */
        if (tp_talking && tp_own) {
            face |= MUSE_BTN_TALK_RELEASE;
        } else if (tp_talking) {
            muse_input_touch_talk(false);   /* the injected hold's release, the way it went in */
        }
        tp_down = false;
        tp_talking = false;
    } else if (pressed && tp_down && tp_on_face && !tp_talking) {
        tp_real = tp_real && muse_touch_real();
        /* Still held on the face: start talking once the hold threshold passes. */
        if (muse_ui_volume_swiping() || muse_ui_swiping() || muse_ui_card_shown()) {
            /* A volume drag or a swipe owns this touch (the pairing prompt's back gesture), or a card over the face
             * (on lv_layer_top; the face tile stays active under it) takes it. */
            tp_on_face = false;
        } else if ((xTaskGetTickCount() - tp_press_tick) >= pdMS_TO_TICKS(TOUCH_HOLD_MS)) {
            /* An injected touch (the console's or the Nordic UART's !IN press=) stays injected: never the gadget's
             * own talk press, which opens a client's start_mic and confirms. It talks through the UI's path, where
             * an injected press may talk at all (muse_input_talk_ok: test, bench and automation images). */
            tp_own = tp_real && muse_touch_real();
            if (tp_own) {
                tp_talking = true;
                face |= MUSE_BTN_TALK_PRESS;
            } else if (muse_input_talk_ok(false)) {
                tp_talking = true;
                muse_input_touch_talk(true);
            } else {
                tp_on_face = false;   /* a release image: an injected hold never talks */
            }
        }
    }
    /* BOOT and the face's hold both talk, one turn: a press of either hands the turn to it (talk_input lets the held
     * press go first), and only the one that holds the turn ends it, so the other, let go, ends nothing. */
    static enum { TALK_NOBODY, TALK_BOOT, TALK_FACE } talk_by;
    if ((boot & MUSE_BTN_TALK_RELEASE) && talk_by == TALK_BOOT) {
        ev |= MUSE_BTN_TALK_RELEASE;
        talk_by = TALK_NOBODY;
    }
    if ((face & MUSE_BTN_TALK_RELEASE) && talk_by == TALK_FACE) {
        ev |= MUSE_BTN_TALK_RELEASE;
        talk_by = TALK_NOBODY;
    }
    /* One talk press a poll, each from its own evidence: BOOT's press in the poll that reports the face's hold comes
     * at the next poll, from BOOT's own last read up (s_boot.up_seq, untouched while it is held), and takes the turn
     * then. */
    static bool boot_due;
    if (boot & MUSE_BTN_TALK_RELEASE) {
        boot_due = false;
    }
    if (face & MUSE_BTN_TALK_PRESS) {
        ev |= MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD;   /* a hold: pairing counts it from its touch-down */
        talk_by = TALK_FACE;
        boot_due = boot_due || (boot & MUSE_BTN_TALK_PRESS);
    } else if ((boot & MUSE_BTN_TALK_PRESS) || boot_due) {
        if (!(boot & MUSE_BTN_TALK_PRESS)) {
            muse_input_press_seen_up(s_boot.up_seq);   /* held back a poll: up at its own last read up */
        }
        ev |= MUSE_BTN_TALK_PRESS;
        talk_by = TALK_BOOT;
        boot_due = false;
    }
    return ev;
}

static void wait_buttons(int timeout_ms)
{
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_boot }, 1, timeout_ms);
}

/*
 * Battery voltage on GPIO1 (ADC1 CH0) through the board's divider. The
 * Waveshare demo reads it uncalibrated; curve-fitting calibration is used
 * when the eFuse bits are present.
 */
static esp_err_t read_power(muse_power_t *out)
{
    int sum = 0;
    for (int i = 0; i < 8; i++) {
        int v;
        ESP_RETURN_ON_ERROR(adc_oneshot_read(s_adc, BATT_ADC, &v), TAG, "adc read");
        sum += v;
    }
    int raw = sum / 8;
    int mv;
    if (s_cali) {
        ESP_RETURN_ON_ERROR(adc_cali_raw_to_voltage(s_cali, raw, &mv), TAG, "adc cali");
    } else {
        mv = raw * 3300 / 4096;   /* 12 dB attenuation, full scale ~3.3 V */
    }
    /* GPIO1 battery sense; divider 3x per vendor/community references. */
    out->battery_mv = mv * 3;   /* divider is 3x on this board (vendor/community refs), not 2x */
    /* Rough Li-ion window: 3.3 V empty, 4.2 V full. Far below empty, no
     * cell is fitted: report no battery rather than 0%. */
    int pct = (out->battery_mv - 3300) * 100 / (4200 - 3300);
    out->battery_pct = out->battery_mv < 2500 ? -1 : pct < 0 ? 0 : pct > 100 ? 100 : pct;
    out->charging = gpio_get_level(CHG_STAT) == 0;   /* charge IC pulls low */
    /* No VBUS sense either: a USB host on the chip's own port is the closest. */
    out->usb = usb_serial_jtag_is_connected();
    return ESP_OK;
}

static esp_err_t power_off(void)
{
    set_brightness(0);
    esp_lcd_panel_disp_on_off(s_panel, false);
    esp_lcd_panel_disp_sleep(s_panel, true);
    gpio_set_level(BATT_EN, 0);   /* release the battery latch */
    /* On USB the latch release does nothing; deep sleep is the closest
     * thing to off. BOOT wakes it. */
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_0, 0);
    esp_deep_sleep_start();
    return ESP_FAIL;
}

/* SAFE mode (muse_board_t.safe_display_off): the backlight off (active high: its PWM's duty 0). */
static void safe_display_off(void)
{
    muse_board_pin_hold(LCD_BL, 0);
}

/* The SAFE key (muse_board_t.safe_key: the way into and out of SAFE): BOOT (GPIO0), read raw. */
static bool safe_key(void)
{
    return muse_gpio_safe_key(GPIO_NUM_0, true);
}


/* NS4150B amp enable: re-assert PA high after the codecs open (the ES8311
 * driver also drives pa_pin; this guards rest/wake cycles where the codec
 * close path disabled it) and log the readback for bring-up. */
static void audio_power(bool on)
{
    gpio_set_direction(PA_EN, GPIO_MODE_INPUT_OUTPUT);
    gpio_set_level(PA_EN, on ? 1 : 0);
    ESP_LOGI(TAG, "audio_power %s: PA GPIO7 readback %d", on ? "on" : "off", gpio_get_level(PA_EN));
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-S3-Touch-LCD-1.54",
    .width = LCD_RES,
    .height = LCD_RES,
    .round = false,
    .touch = true,
    .diagonal_in = 1.54f,
    .talk_button = "BOOT",
    /* BOOT is on the side edge, toward the top of the puck. */
    .talk_hint = { LV_ALIGN_TOP_LEFT, 20, 16 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .panel_sleep = panel_sleep,
    .display_pause = display_pause,
    .audio_init = audio_init,
    .audio_power = audio_power,
    .mic_slot = 0,   /* one mic */
    .set_mic_gain = NULL,   /* default: esp_codec_dev_set_in_gain */
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = read_power,
    .charged = MUSE_CHARGED_PERCENT,   /* percent fallback: no charge line */
    .power_off = power_off,
    .safe_key = safe_key,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
