#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_axs15231b.h"
#include "lvgl.h"
#include "lcd_init_cmds.h"

#define LCD_H_RES          320
#define LCD_V_RES          480
#define LCD_HOST           SPI2_HOST
#define LCD_PIXEL_CLOCK_HZ (32 * 1000 * 1000) /* AXS15231B max, as Arduino_GFX */

/* Guition JC3248W535 / JC3248W535C / JC3248W535EN pinout */
#define PIN_LCD_CS         GPIO_NUM_45
#define PIN_LCD_SCLK       GPIO_NUM_47
#define PIN_LCD_D0         GPIO_NUM_21
#define PIN_LCD_D1         GPIO_NUM_48
#define PIN_LCD_D2         GPIO_NUM_40
#define PIN_LCD_D3         GPIO_NUM_39
#define PIN_LCD_BL         GPIO_NUM_1

/* Capacitive touch (AXS15231B, I2C 0x3B) */
#define PIN_TOUCH_SDA      GPIO_NUM_4
#define PIN_TOUCH_SCL      GPIO_NUM_8
#define PIN_TOUCH_RST      GPIO_NUM_12
#define PIN_TOUCH_INT      GPIO_NUM_11
#define TOUCH_I2C_HZ       400000

static const char *TAG = "JC3248W535";
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_panel_io;
static lv_display_t *s_display;
static esp_lcd_touch_handle_t s_touch;

/*
 * The LVGL frame buffers live in PSRAM, which the SPI DMA cannot read
 * directly for a 300 KB transfer ("Failed to allocate priv TX buffer").
 * The frame is therefore sent in bands of LCD_CHUNK_LINES rows, copied into
 * two small DMA-capable buffers in internal RAM (ping-pong).
 * The AXS15231B driver sends RAMWR for the band at y=0 and RAMWRC for the
 * following ones, so the full frame is streamed in order.
 */
#define LCD_CHUNK_LINES    40
#define LCD_CHUNK_PIXELS   (LCD_H_RES * LCD_CHUNK_LINES)

static uint16_t *s_dma_buf[2];
static SemaphoreHandle_t s_dma_free;   /* counts free DMA buffers (0..2) */

/* Called from ISR when one band has been sent: its DMA buffer is free again. */
static bool lcd_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                 esp_lcd_panel_io_event_data_t *edata,
                                 void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_dma_free, &woken);
    return woken == pdTRUE;
}

/* LVGL 9 tick source: milliseconds since boot */
static uint32_t lvgl_tick_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    esp_lcd_panel_handle_t panel =
        (esp_lcd_panel_handle_t)lv_display_get_user_data(disp);

    /* LV_DISPLAY_RENDER_MODE_FULL: area is always the whole screen. */
    const int w = lv_area_get_width(area);
    const int h = lv_area_get_height(area);
    const uint16_t *src = (const uint16_t *)px_map;
    int idx = 0;

    for (int y = 0; y < h; y += LCD_CHUNK_LINES) {
        int lines = (h - y) < LCD_CHUNK_LINES ? (h - y) : LCD_CHUNK_LINES;
        size_t px = (size_t)w * lines;

        /* Wait until one of the two DMA buffers is free. */
        xSemaphoreTake(s_dma_free, portMAX_DELAY);
        memcpy(s_dma_buf[idx], src + (size_t)y * w, px * sizeof(uint16_t));
        /* The panel expects big-endian RGB565 over SPI: swap the bytes. */
        lv_draw_sw_rgb565_swap(s_dma_buf[idx], px);

        esp_err_t err = esp_lcd_panel_draw_bitmap(
            panel, area->x1, area->y1 + y, area->x2 + 1, area->y1 + y + lines,
            s_dma_buf[idx]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_lcd_panel_draw_bitmap: %s", esp_err_to_name(err));
            xSemaphoreGive(s_dma_free);
        }
        idx ^= 1;
    }

    /* Wait for both buffers to be released (last bands sent). */
    xSemaphoreTake(s_dma_free, portMAX_DELAY);
    xSemaphoreTake(s_dma_free, portMAX_DELAY);
    xSemaphoreGive(s_dma_free);
    xSemaphoreGive(s_dma_free);

    static bool first = true;
    if (first) {
        first = false;
        ESP_LOGI(TAG, "Premiere image envoyee a l'ecran");
    }
    lv_display_flush_ready(disp);
}

static esp_err_t touch_init(void)
{
    /* Hardware reset of the touch controller, as in the working Arduino sample */
    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << PIN_TOUCH_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&rst_cfg), TAG, "touch RST config failed");
    gpio_set_level(PIN_TOUCH_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(200));
    gpio_set_level(PIN_TOUCH_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_TOUCH_SDA,
        .scl_io_num = PIN_TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &bus), TAG, "I2C bus init failed");

    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_AXS15231B_CONFIG();
    io_cfg.scl_speed_hz = TOUCH_I2C_HZ;
    esp_lcd_panel_io_handle_t io;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(bus, &io_cfg, &io), TAG, "touch IO init failed");

    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = LCD_H_RES,
        .y_max = LCD_V_RES,
        .rst_gpio_num = GPIO_NUM_NC,   /* reset done above */
        .int_gpio_num = GPIO_NUM_NC,   /* polled by LVGL */
    };
    ESP_RETURN_ON_ERROR(esp_lcd_touch_new_i2c_axs15231b(io, &tp_cfg, &s_touch), TAG, "touch init failed");
    return ESP_OK;
}

static void lvgl_touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    uint16_t x, y;
    uint8_t cnt = 0;

    data->state = LV_INDEV_STATE_RELEASED;
    if (esp_lcd_touch_read_data(s_touch) != ESP_OK) {
        return;
    }
    if (esp_lcd_touch_get_coordinates(s_touch, &x, &y, NULL, &cnt, 1) && cnt > 0) {
        /* The controller sometimes returns garbage values: ignore them */
        if (x >= LCD_H_RES || y >= LCD_V_RES) {
            return;
        }
        data->point.x = x;
        data->point.y = y;
        data->state = LV_INDEV_STATE_PRESSED;
    }
}

static void button_event_cb(lv_event_t *e)
{
    static uint32_t count;
    lv_obj_t *label = lv_event_get_user_data(e);
    lv_label_set_text_fmt(label, "Touchez-moi : %lu", (unsigned long)++count);
    ESP_LOGI(TAG, "Bouton appuye (%lu)", (unsigned long)count);
}

static esp_err_t backlight_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << PIN_LCD_BL,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "backlight GPIO config failed");
    /* GPIO1 is active HIGH on the JC3248W535. */
    ESP_RETURN_ON_ERROR(gpio_set_level(PIN_LCD_BL, 1), TAG, "backlight enable failed");
    return ESP_OK;
}

static esp_err_t display_init(void)
{
    s_dma_free = xSemaphoreCreateCounting(2, 2);
    ESP_RETURN_ON_FALSE(s_dma_free, ESP_ERR_NO_MEM, TAG, "semaphore alloc failed");
    for (int i = 0; i < 2; i++) {
        s_dma_buf[i] = heap_caps_malloc(LCD_CHUNK_PIXELS * sizeof(uint16_t),
                                        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        ESP_RETURN_ON_FALSE(s_dma_buf[i], ESP_ERR_NO_MEM, TAG, "DMA buffer alloc failed");
    }

    const spi_bus_config_t buscfg = AXS15231B_PANEL_BUS_QSPI_CONFIG(
        PIN_LCD_SCLK, PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3,
        LCD_CHUNK_PIXELS * sizeof(uint16_t));

    ESP_RETURN_ON_ERROR(
        spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO),
        TAG, "QSPI bus init failed");

    const esp_lcd_panel_io_spi_config_t io_cfg =
        AXS15231B_PANEL_IO_QSPI_CONFIG(PIN_LCD_CS, lcd_color_trans_done, NULL);

    esp_lcd_panel_io_spi_config_t io_cfg_mutable = io_cfg;
    io_cfg_mutable.pclk_hz = LCD_PIXEL_CLOCK_HZ;

    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST,
                                 &io_cfg_mutable, &s_panel_io),
        TAG, "panel IO init failed");

    const axs15231b_vendor_config_t vendor_cfg = {
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags = {
            .use_qspi_interface = 1,
        },
    };

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1, /* reset is sent in-band over QSPI */
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = (void *)&vendor_cfg,
    };

    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_axs15231b(s_panel_io, &panel_cfg, &s_panel),
        TAG, "AXS15231B panel creation failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "panel reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "panel init failed");

    /*
     * Do NOT call esp_lcd_panel_disp_on_off(panel, true) here: in
     * esp_lcd_axs15231b 1.0.0 the meaning is inverted (true sends DISPOFF 0x28)
     * and the screen goes black. DISPON (0x29) is already in lcd_init_cmds.
     */

    return ESP_OK;
}

static void make_demo_ui(void)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101827), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    /* No scrolling / scrollbar: everything must fit in 320 x 480 */
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(scr, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "GUITION  |  ESP-IDF 5.5");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);

    lv_obj_t *subtitle = lv_label_create(scr);
    lv_label_set_text(subtitle, "JC3248W535 - LVGL 9.0 / QSPI");
    lv_obj_set_style_text_color(subtitle, lv_color_hex(0xAFC3D9), 0);
    lv_obj_set_style_text_font(subtitle, &lv_font_montserrat_14, 0);
    lv_obj_align(subtitle, LV_ALIGN_TOP_MID, 0, 44);

    /* Left card: primitive shapes */
    lv_obj_t *card = lv_obj_create(scr);
    lv_obj_set_size(card, 292, 192);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 82);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1D2B40), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x344B68), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *shape_title = lv_label_create(card);
    lv_label_set_text(shape_title, "FORMES GRAPHIQUES");
    lv_obj_set_style_text_color(shape_title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(shape_title, &lv_font_montserrat_16, 0);
    lv_obj_align(shape_title, LV_ALIGN_TOP_MID, 0, 3);

    lv_obj_t *rect = lv_obj_create(card);
    lv_obj_set_size(rect, 76, 48);
    lv_obj_align(rect, LV_ALIGN_TOP_LEFT, 16, 44);
    lv_obj_set_style_bg_color(rect, lv_color_hex(0x20C997), 0);
    lv_obj_set_style_border_width(rect, 0, 0);
    lv_obj_set_style_radius(rect, 9, 0);

    lv_obj_t *circle = lv_obj_create(card);
    lv_obj_set_size(circle, 48, 48);
    lv_obj_align(circle, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_set_style_bg_color(circle, lv_color_hex(0xFFB020), 0);
    lv_obj_set_style_border_width(circle, 0, 0);
    lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, 0);

    lv_obj_t *square = lv_obj_create(card);
    lv_obj_set_size(square, 44, 44);
    lv_obj_align(square, LV_ALIGN_TOP_RIGHT, -18, 46);
    lv_obj_set_style_bg_color(square, lv_color_hex(0x6C8CFF), 0);
    lv_obj_set_style_border_width(square, 0, 0);
    lv_obj_set_style_radius(square, 4, 0);

    lv_obj_t *line = lv_line_create(card);
    static lv_point_precise_t line_points[] = {{14, 116}, {266, 116}};
    lv_line_set_points(line, line_points, 2);
    lv_obj_set_style_line_color(line, lv_color_hex(0xF06A8B), 0);
    lv_obj_set_style_line_width(line, 4, 0);
    lv_obj_set_style_line_rounded(line, true, 0);

    lv_obj_t *shape_caption = lv_label_create(card);
    lv_label_set_text(shape_caption, "Rectangle     Cercle     Carre");
    lv_obj_set_style_text_color(shape_caption, lv_color_hex(0xC6D4E3), 0);
    lv_obj_set_style_text_font(shape_caption, &lv_font_montserrat_14, 0);
    lv_obj_align(shape_caption, LV_ALIGN_BOTTOM_MID, 0, -4);

    /* Text and LVGL widget example */
    lv_obj_t *text_title = lv_label_create(scr);
    lv_label_set_text(text_title, "AFFICHAGE DE TEXTE");
    lv_obj_set_style_text_color(text_title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(text_title, &lv_font_montserrat_16, 0);
    lv_obj_align(text_title, LV_ALIGN_TOP_MID, 0, 294);

    lv_obj_t *hello = lv_label_create(scr);
    lv_label_set_text(hello, "Bonjour le monde !");
    lv_obj_set_style_text_color(hello, lv_color_hex(0x55D6BE), 0);
    lv_obj_set_style_text_font(hello, &lv_font_montserrat_24, 0);
    lv_obj_align(hello, LV_ALIGN_TOP_MID, 0, 324);

    /* Touch test button */
    lv_obj_t *btn = lv_button_create(scr);
    lv_obj_set_size(btn, 200, 44);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, 372);
    lv_obj_t *btn_label = lv_label_create(btn);
    lv_label_set_text(btn_label, "Touchez-moi : 0");
    lv_obj_center(btn_label);
    lv_obj_add_event_cb(btn, button_event_cb, LV_EVENT_CLICKED, btn_label);

    lv_obj_t *info = lv_label_create(scr);
    lv_label_set_text(info, "IPS 320 x 480 | RGB565 | QSPI 32 MHz");
    lv_obj_set_style_text_color(info, lv_color_hex(0xAFC3D9), 0);
    lv_obj_set_style_text_font(info, &lv_font_montserrat_14, 0);
    lv_obj_set_width(info, LCD_H_RES - 20);
    lv_label_set_long_mode(info, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(info, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(info, LV_ALIGN_BOTTOM_MID, 0, -14);
}

void app_main(void)
{
    ESP_LOGI(TAG, "Initialisation du Guition JC3248W535");
    ESP_ERROR_CHECK(backlight_init());
    ESP_ERROR_CHECK(display_init());

    lv_init();
    lv_tick_set_cb(lvgl_tick_cb);

    s_display = lv_display_create(LCD_H_RES, LCD_V_RES);
    lv_display_set_color_format(s_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(s_display, lvgl_flush_cb);
    lv_display_set_user_data(s_display, s_panel);

    /*
     * QSPI AXS15231B requires complete-frame streaming.
     * Two full-frame buffers are allocated in the board's 8 MB OPI PSRAM.
     */
    const size_t frame_bytes = LCD_H_RES * LCD_V_RES * 2;
    void *buf1 = heap_caps_malloc(frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    void *buf2 = heap_caps_malloc(frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf1 || !buf2) {
        ESP_LOGE(TAG, "Impossible d'allouer les buffers LVGL en PSRAM");
        abort();
    }

    lv_display_set_buffers(s_display, buf1, buf2, frame_bytes,
                           LV_DISPLAY_RENDER_MODE_FULL);

    if (touch_init() == ESP_OK) {
        lv_indev_t *indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, lvgl_touch_read_cb);
    } else {
        ESP_LOGW(TAG, "Tactile non disponible");
    }

    make_demo_ui();
    ESP_LOGI(TAG, "Interface LVGL creee");

    while (1) {
        uint32_t delay_ms = lv_timer_handler();
        if (delay_ms > 20) delay_ms = 20;
        if (delay_ms < 5) delay_ms = 5;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}
