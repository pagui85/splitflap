#include "kubernetes_welcome_art.hpp"
#include "esp_cache.h"
#include <cstdlib>
#include "driver/gpio.h"
// SPDX-License-Identifier: Apache-2.0
#include "bringup_display.hpp"
#include "dashboard.hpp"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include "driver/i2c_master.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_lcd_dsi.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "sdkconfig.h"

extern "C" esp_lcd_dpi_panel_config_t waveshare_7e_dpi_config(void);

namespace bringup::display {
namespace {
constexpr char kTag[] = "waveshare_7e";
static_assert(LV_DRAW_BUF_STRIDE_ALIGN == 1, "The RGB565 flush requires packed strips.");
constexpr int kWidth = 1280;
constexpr int kHeight = 800;
constexpr int kStripLines = 20;
constexpr size_t kFrameBytes = kWidth * kHeight * sizeof(uint16_t);
constexpr size_t kStripBytes = kWidth * kStripLines * sizeof(uint16_t);
constexpr int kI2cTimeout = 30;
constexpr uint8_t kBridgeAddress = 0x45;
constexpr bool kRotate = CONFIG_BRINGUP_WAVESHARE_ROTATION == 180;

enum class State { Off, Starting, Running, Failed };
std::atomic<State> state{State::Off};
std::atomic<bool> hardware_pattern_mode{false};
std::atomic<bool> framebuffer_test_mode{false};
std::atomic<bool> kubernetes_welcome_mode{false};

std::atomic<bool> dcs_probe_mode{false};

unsigned test_lane_mbps = 1250;
unsigned test_pixel_mhz = 80;


std::atomic<const char *> stage{"manual_start_required"};
std::atomic<const char *> touch_status{"off"};
std::atomic<esp_err_t> last_error{ESP_OK};
std::atomic<uint32_t> frames_x10{0};
std::atomic<uint32_t> cpu_percent{0};
std::atomic<int> touch_address{0};
std::atomic<uint32_t> flush_errors{0};
std::atomic<bool> reported_flush_failure{false};
uint32_t frame_count; // ISR writes and the UI task samples.
i2c_master_bus_handle_t i2c{};
i2c_master_dev_handle_t bridge{};
esp_ldo_channel_handle_t ldo{};
esp_lcd_dsi_bus_handle_t dsi{};
esp_lcd_panel_io_handle_t dbi{};
esp_lcd_panel_handle_t panel{};
esp_lcd_panel_io_handle_t touch_io{};
esp_lcd_touch_handle_t touch{};
uint16_t native_x = kWidth;
uint16_t native_y = kHeight;
uint16_t *strip{};

const char *state_name()
{
    switch (state.load()) {
    case State::Off: return "off";
    case State::Starting: return "starting";
    case State::Running: return "streaming_unverified";
    case State::Failed: return "failed";
    }
    return "unknown";
}

void delay_ms(unsigned duration)
{
    vTaskDelay(pdMS_TO_TICKS(duration) + 1);
}

esp_err_t bridge_write(uint8_t reg, uint8_t value)
{
    const uint8_t bytes[] = {reg, value};
    return i2c_master_transmit(bridge, bytes, sizeof(bytes), kI2cTimeout);
}

bool IRAM_ATTR frame_complete(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t *, void *)
{
    __atomic_fetch_add(&frame_count, 1, __ATOMIC_RELAXED);
    return false;
}

esp_err_t setup_panel()
{
    stage = "psram";
    if (!esp_psram_is_initialized() || heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < kFrameBytes)
        return ESP_ERR_NO_MEM;
    strip = static_cast<uint16_t *>(heap_caps_malloc(kStripBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!strip) return ESP_ERR_NO_MEM;
    stage = "display_i2c";
    i2c_master_bus_config_t bus{};
    bus.i2c_port = I2C_NUM_0;
    bus.sda_io_num = GPIO_NUM_0;
    bus.scl_io_num = GPIO_NUM_1;
    bus.clk_source = I2C_CLK_SRC_DEFAULT;
    bus.glitch_ignore_cnt = 7;
    // Use only the verified external pull-ups on the J6 system I2C bus.
    auto err = i2c_new_master_bus(&bus, &i2c);
    if (err != ESP_OK) return err;
    err = i2c_master_probe(i2c, kBridgeAddress, kI2cTimeout);
    if (err != ESP_OK) return err;
    i2c_device_config_t device{};
    device.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    device.device_address = kBridgeAddress;
    device.scl_speed_hz = 100000;
    err = i2c_master_bus_add_device(i2c, &device, &bridge);
    if (err != ESP_OK) return err;

    stage = "dphy";
    esp_ldo_channel_config_t rail{};
    rail.chan_id = 3;
    rail.voltage_mv = 2500;
    err = esp_ldo_acquire_channel(&rail, &ldo);
    if (err != ESP_OK) return err;
    esp_lcd_dsi_bus_config_t host{};
    host.bus_id = 0;
    host.num_data_lanes = 2;
    
    host.lane_bit_rate_mbps =
        hardware_pattern_mode.load() ? test_lane_mbps : 1250;

    ESP_LOGI(kTag, "DSI lane bitrate: %u Mbps",
             unsigned(host.lane_bit_rate_mbps));

    err = esp_lcd_new_dsi_bus(&host, &dsi);
    if (err != ESP_OK) return err;
    const esp_lcd_dbi_io_config_t commands{0, 8, 8};
    err = esp_lcd_new_panel_io_dbi(dsi, &commands, &dbi);
    if (err != ESP_OK) return err;

    stage = "panel_bridge";
    // Waveshare esp_lcd_dsi 1.0.8 sequence, on the U213's display bus.
    // Keep the backlight off until the first LVGL frame is written.
    constexpr uint8_t sequence[][2] = {{0xc0, 1}, {0xc2, 1}, {0xac, 1},
                                       {0xab, 255}, {0xaa, 1}, {0xad, 1}};
    for (const auto &command : sequence) {
        err = bridge_write(command[0], command[1]);
        if (err != ESP_OK) return err;
    }
    delay_ms(1000);

    stage = "dpi_framebuffer";
    // Use the exact 7E timings from the pinned Waveshare component. Bypass
    // its constructor, which configures GPIO7/8 and owns the wrong I2C bus.
    auto dpi = waveshare_7e_dpi_config();
    dpi.dpi_clock_freq_mhz =
        hardware_pattern_mode.load() ? test_pixel_mhz : 60;
    ESP_LOGI(kTag, "DPI pixel clock: %u MHz", unsigned(dpi.dpi_clock_freq_mhz));

    if (hardware_pattern_mode.load() && !dcs_probe_mode.load()) {
        dpi.in_color_format = LCD_COLOR_FMT_RGB888;
        dpi.out_color_format = LCD_COLOR_FMT_RGB888;

        ESP_LOGI(kTag, "Experimental RGB888 pattern mode");
    }


    if (!hardware_pattern_mode.load()) {
        dpi.in_color_format = LCD_COLOR_FMT_RGB565;
        dpi.out_color_format = LCD_COLOR_FMT_RGB888;

        ESP_LOGI(kTag,
            "RGB565 framebuffer -> RGB888 DSI output");
    }

    err = esp_lcd_new_panel_dpi(dsi, &dpi, &panel);
    if (err != ESP_OK) return err;
    void *frame = nullptr;
    err = esp_lcd_dpi_panel_get_frame_buffer(panel, 1, &frame);
    if (err != ESP_OK) return err;
    if (!esp_ptr_external_ram(frame)) return ESP_ERR_INVALID_STATE;

    stage = "panel_commands";
    err = esp_lcd_panel_io_tx_param(dbi, LCD_CMD_SWRESET, nullptr, 0);
    if (err != ESP_OK) return err;
    delay_ms(120);
    const uint8_t zero = 0;
    err = esp_lcd_panel_io_tx_param(dbi, LCD_CMD_MADCTL, &zero, 1);
    if (err != ESP_OK) return err;

    if (!dcs_probe_mode.load()) {
        const uint8_t format = 0x77;

        err = esp_lcd_panel_io_tx_param(
            dbi, 0x3A, &format, 1);

        ESP_LOGI(kTag, "DCS COLMOD RGB888: %s",
                 esp_err_to_name(err));

        if (err != ESP_OK) return err;

        delay_ms(20);
    }

    err = esp_lcd_panel_io_tx_param(dbi, LCD_CMD_SLPOUT, &zero, 1);
    if (err != ESP_OK) return err;
    delay_ms(120);
    err = esp_lcd_panel_io_tx_param(dbi, LCD_CMD_DISPON, &zero, 1);
    if (err != ESP_OK) return err;
    delay_ms(20);

    if (dcs_probe_mode.load()) {
        stage = "dcs_readback";

        struct DcsRegister {
            uint8_t address;
            size_t length;
            const char *name;
        };

        constexpr DcsRegister registers[] = {
            {0x04, 3, "Display ID"},
            {0x09, 4, "Display status"},
            {0x0A, 1, "Power mode"},
            {0x0B, 1, "Address mode"},
            {0x0C, 1, "Pixel format"},
            {0x0D, 1, "Display mode"},
            {0x0E, 1, "Signal mode"},
            {0x0F, 1, "Diagnostic result"},
            {0xDA, 1, "ID1"},
            {0xDB, 1, "ID2"},
            {0xDC, 1, "ID3"}
        };

        std::puts("--- MIPI DSI register readback ---");

        for (const auto &reg : registers) {
            uint8_t data[4] = {0xA5, 0xA5, 0xA5, 0xA5};

            std::printf("Reading 0x%02X (%s)...\n",
                        reg.address, reg.name);
            std::fflush(stdout);

            auto rc = esp_lcd_panel_io_rx_param(
                dbi, reg.address, data, reg.length);

            std::printf("DCS 0x%02X: %s",
                        reg.address, esp_err_to_name(rc));

            if (rc == ESP_OK) {
                std::printf(" |");
                for (size_t i = 0; i < reg.length; ++i)
                    std::printf(" %02X", data[i]);
            }

            std::printf("\n");
            std::fflush(stdout);
            delay_ms(50);
        }

        std::puts("--- DSI readback complete ---");
        return ESP_OK;
    }

    esp_lcd_dpi_panel_event_callbacks_t callbacks{};
    callbacks.on_frame_buf_complete = frame_complete;
    err = esp_lcd_dpi_panel_register_event_callbacks(panel, &callbacks, nullptr);
    if (err != ESP_OK) return err;
    return esp_lcd_panel_init(panel);
}

esp_err_t setup_touch()
{
    // Confirm the controller and read the configured coordinate range
    // before installing the touch driver. No address straps are driven.
    for (uint8_t address : {uint8_t{0x14}, uint8_t{0x5d}}) {
        if (i2c_master_probe(i2c, address, kI2cTimeout) != ESP_OK) continue;
        i2c_device_config_t probe{};
        probe.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        probe.device_address = address;
        probe.scl_speed_hz = 100000;
        i2c_master_dev_handle_t dev{};
        auto result = i2c_master_bus_add_device(i2c, &probe, &dev);
        if (result != ESP_OK) return result;
        const uint8_t product_reg[] = {0x81, 0x40};
        const uint8_t config_reg[] = {0x80, 0x48};
        uint8_t id[4]{};
        uint8_t resolution[4]{};
        result = i2c_master_transmit_receive(dev, product_reg, sizeof(product_reg), id, sizeof(id), kI2cTimeout);
        if (result == ESP_OK && (std::memcmp(id, "911", 3) == 0 ||
                                 std::memcmp(id, "9271", 4) == 0))
            result = i2c_master_transmit_receive(dev, config_reg, sizeof(config_reg), resolution,
                                                 sizeof(resolution), kI2cTimeout);
        else
            result = ESP_ERR_NOT_SUPPORTED;
        i2c_master_bus_rm_device(dev);
        if (result != ESP_OK) continue;
        native_x = resolution[0] | (uint16_t(resolution[1]) << 8);
        native_y = resolution[2] | (uint16_t(resolution[3]) << 8);
        if (native_x < 2 || native_y < 2) continue;

        esp_lcd_panel_io_i2c_config_t io{};
        io.dev_addr = address;
        io.control_phase_bytes = 1;
        io.lcd_cmd_bits = 16;
        io.flags.disable_control_phase = true;
        io.transaction_timeout_ms = kI2cTimeout;
        io.scl_speed_hz = 100000;
        result = esp_lcd_new_panel_io_i2c(i2c, &io, &touch_io);
        if (result != ESP_OK) return result;
        esp_lcd_touch_config_t config{};
        config.x_max = native_x;
        config.y_max = native_y;
        config.rst_gpio_num = GPIO_NUM_NC;
        config.int_gpio_num = GPIO_NUM_NC;
        result = esp_lcd_touch_new_i2c_gt911(touch_io, &config, &touch);
        if (result != ESP_OK) {
            esp_lcd_panel_io_del(touch_io);
            touch_io = nullptr;
            return result;
        }
        touch_address = address;
        ESP_LOGI(kTag, "Goodix %.4s at 0x%02x, raw extent %u x %u, polling",
                 reinterpret_cast<const char *>(id),
                 address, native_x, native_y);
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

void touch_read(lv_indev_t *, lv_indev_data_t *data)
{
    esp_lcd_touch_point_data_t point{};
    uint8_t count = 0;
    const auto result = esp_lcd_touch_read_data(touch);
    if (result == ESP_OK) esp_lcd_touch_get_data(touch, &point, &count, 1);
    touch_status = result == ESP_OK ? "gt911_polling" : "read_error";
    data->state = count ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (!count) {
        update_marker(0, 0, 0, 0, false);
        return;
    }
    int x = point.x;
    int y = point.y;
    int xmax = native_x;
    int ymax = native_y;
    // Automatically orient portrait touch coordinates
    // to match the landscape display.
    bool swap_xy = native_x < native_y;

#if CONFIG_BRINGUP_WAVESHARE_TOUCH_SWAP_XY
    swap_xy = true;
#endif

    if (swap_xy) {
        std::swap(x, y);
        std::swap(xmax, ymax);
    }
    x = std::clamp(x, 0, xmax - 1) * (kWidth - 1) / (xmax - 1);
    y = std::clamp(y, 0, ymax - 1) * (kHeight - 1) / (ymax - 1);
#if CONFIG_BRINGUP_WAVESHARE_TOUCH_MIRROR_X
    x = kWidth - 1 - x;
#endif
#if CONFIG_BRINGUP_WAVESHARE_TOUCH_MIRROR_Y
    y = kHeight - 1 - y;
#endif
    if (kRotate) {
        x = kWidth - 1 - x;
        y = kHeight - 1 - y;
    }
    data->point.x = x;
    data->point.y = y;
    update_marker(point.x, point.y, x, y, true);
}

uint32_t ticks() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    int x1 = area->x1;
    int y1 = area->y1;
    int x2 = area->x2 + 1;
    int y2 = area->y2 + 1;
    if (kRotate) {
        auto *start = reinterpret_cast<uint16_t *>(pixels);
        std::reverse(start, start + (x2 - x1) * (y2 - y1));
        const int left = kWidth - x2;
        const int top = kHeight - y2;
        x2 = kWidth - x1;
        y2 = kHeight - y1;
        x1 = left;
        y1 = top;
    }
    // With DMA2D disabled IDF copies synchronously and writes back the
    // destination cache before the DSI scanout DMA reads it.
    const auto result = esp_lcd_panel_draw_bitmap(panel, x1, y1, x2, y2, pixels);
    if (result != ESP_OK) {
        ++flush_errors;
        if (!reported_flush_failure.exchange(true)) ESP_LOGE(kTag, "Flush: %s", esp_err_to_name(result));
    }
    lv_display_flush_ready(display);
}

void release_hardware()
{
    if (touch) esp_lcd_touch_del(touch);
    if (touch_io) esp_lcd_panel_io_del(touch_io);
    if (panel) esp_lcd_panel_del(panel);
    if (dbi) esp_lcd_panel_io_del(dbi);
    if (dsi) esp_lcd_del_dsi_bus(dsi);
    if (ldo) esp_ldo_release_channel(ldo);
    if (bridge) i2c_master_bus_rm_device(bridge);
    if (i2c) i2c_del_master_bus(i2c);
    heap_caps_free(strip);
}

void task(void *)
{
    auto result = setup_panel();

    if (result == ESP_OK && framebuffer_test_mode.load()) {
        stage = "framebuffer_test";

        void *fb = nullptr;

        result = esp_lcd_dpi_panel_get_frame_buffer(
            panel, 1, &fb);

        if (result == ESP_OK) {
            auto *pixels = static_cast<uint8_t *>(fb);

            constexpr uint8_t colors[][3] = {
                {255, 255, 255},
                {255, 255, 0},
                {0, 255, 255},
                {0, 255, 0},
                {255, 0, 255},
                {255, 0, 0},
                {0, 0, 255},
                {0, 0, 0}
            };

            if (kubernetes_welcome_mode.load()) {
                size_t offset = 0;
                for (size_t i = 0; i < sizeof(welcome_runs); i += 3) {
                    unsigned count = unsigned(welcome_runs[i]) |
                                     (unsigned(welcome_runs[i+1]) << 8);
                    const auto *c = welcome_palette + 3 * welcome_runs[i+2];
                    while (count--) {
                        pixels[offset++] = c[2];
                        pixels[offset++] = c[1];
                        pixels[offset++] = c[0];
                    }
                    if ((i % 768) == 0) delay_ms(1);
                }
                ESP_LOGI(kTag, "Welcome to Kubernetes: %u bytes drawn", unsigned(offset));
            } else
            for (int y = 0; y < kHeight; ++y) {
                for (int x = 0; x < kWidth; ++x) {
                    size_t offset =
                        (size_t(y) * kWidth + x) * 3;

                    const auto &c = colors[x * 8 / kWidth];

                    pixels[offset]     = c[0];
                    pixels[offset + 1] = c[1];
                    pixels[offset + 2] = c[2];
                }

                if ((y % 32) == 0) delay_ms(1);
            }

            result = esp_cache_msync(
                fb, size_t(kWidth) * kHeight * 3,
                ESP_CACHE_MSYNC_FLAG_DIR_C2M);

            ESP_LOGI(kTag,
                "Framebuffer cache sync: %s",
                esp_err_to_name(result));
        }

        if (result == ESP_OK) {
            result = brightness(50);
        }

        if (result == ESP_OK) {
            state = State::Running;

            ESP_LOGI(kTag,
                "RGB888 PSRAM framebuffer test active");

            while (true) {
                ESP_LOGI(kTag, "DMA frames: %u",
                    unsigned(__atomic_load_n(
                        &frame_count, __ATOMIC_RELAXED)));

                delay_ms(2000);
            }
        }

        last_error = result;
        state = State::Failed;
        release_hardware();
        vTaskDelete(nullptr);
        return;
    }


    if (dcs_probe_mode.load() && result == ESP_OK) {
        stage = "dcs_complete";
        state = State::Running;

        std::puts("DCS diagnostic finished. Reboot for another test.");

        while (true) {
            delay_ms(1000);
        }
    }


    if (result == ESP_OK && hardware_pattern_mode.load()) {
        stage = "hardware_pattern";

        result = esp_lcd_dpi_panel_set_pattern(
            panel, MIPI_DSI_PATTERN_BAR_VERTICAL);

        ESP_LOGI(kTag, "Hardware color bars: %s",
                 esp_err_to_name(result));

        if (result == ESP_OK) {
            delay_ms(500);

            result = brightness(50);

            ESP_LOGI(kTag, "Backlight: %s",
                     esp_err_to_name(result));
        }

        if (result == ESP_OK) {
            state = State::Running;
            ESP_LOGI(kTag,
                "Hardware pattern active; LVGL bypassed.");

            while (true) {
                delay_ms(1000);
            }
        }

        last_error = result;
        release_hardware();
        state = State::Failed;
        vTaskDelete(nullptr);
        return;
    }

    lv_display_t *display = nullptr;
    if (result == ESP_OK) {
        stage = "lvgl";
        lv_init();
        lv_tick_set_cb(ticks);
        display = lv_display_create(kWidth, kHeight);
        if (!display) result = ESP_ERR_NO_MEM;
    }
    if (result != ESP_OK) {
        last_error = result;
        ESP_LOGE(kTag, "%s: %s. Headless services remain available.", stage.load(), esp_err_to_name(result));
        release_hardware();
        state = State::Failed;
        vTaskDelete(nullptr);
        return;
    }

    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, strip, nullptr, kStripBytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    const auto touch_result = setup_touch();
    touch_status = touch_result == ESP_OK ? "gt911_polling" : "unavailable";
    if (touch_result == ESP_OK) {
        lv_indev_t *input = lv_indev_create();
        if (input) {
            lv_indev_set_type(input, LV_INDEV_TYPE_POINTER);
            lv_indev_set_display(input, display);
            lv_indev_set_read_cb(input, touch_read);
        } else {
            touch_status = "input_allocation_failed";
        }
    } else {
        ESP_LOGW(kTag, "Touch: %s", esp_err_to_name(touch_result));
    }
    create_dashboard(display, std::strcmp(touch_status.load(), "gt911_polling") == 0);
    lv_refr_now(display);
    const auto light = brightness(40);
    if (light != ESP_OK) ESP_LOGW(kTag, "Backlight: %s", esp_err_to_name(light));
    stage = "scanout";
    state = State::Running;
    ESP_LOGI(kTag, "RGB565 1280x800, %u-byte PSRAM framebuffer, %u-byte internal strip. Verify panel visually.",
             unsigned(kFrameBytes), unsigned(kStripBytes));

    uint32_t sample_time = ticks();
    uint32_t last_frame = __atomic_load_n(&frame_count, __ATOMIC_RELAXED);
    while (true) {
        const auto next = lv_timer_handler();
        const uint32_t now = ticks();
        const uint32_t elapsed = now - sample_time;
        if (elapsed >= 1000) {
            const uint32_t frames = __atomic_load_n(&frame_count, __ATOMIC_RELAXED);
            frames_x10 = (frames - last_frame) * 10000u / elapsed;
            last_frame = frames;
            sample_time = now;
            cpu_percent = 100 - std::min<uint32_t>(100,
                (ulTaskGetIdleRunTimePercentForCore(0) + ulTaskGetIdleRunTimePercentForCore(1)) / 2);
        }
        delay_ms(std::clamp<uint32_t>(next, 5, 25));
    }
}
}

const char *touch_state() { return touch_status.load(); }

esp_err_t brightness(unsigned percent)
{
    return bridge_write(0xab, 255 - 255 * std::min(percent, 100u) / 100);
}

int health_fields(char *output, std::size_t capacity)
{
    return std::snprintf(output, capacity,
        ",\"display_7e\":\"%s\",\"display_stage\":\"%s\",\"display_error\":\"%s\","
        "\"touch\":\"%s\",\"touch_address\":%d,\"framebuffer_bytes\":%u,"
        "\"display_frames_x10\":%" PRIu32 ",\"display_flush_errors\":%" PRIu32 ",\"cpu_busy_percent\":%" PRIu32,
        state_name(), stage.load(), esp_err_to_name(last_error.load()), touch_status.load(), touch_address.load(),
        state == State::Running ? unsigned(kFrameBytes) : 0, frames_x10.load(), flush_errors.load(), cpu_percent.load());
}

int console(int argc, char **argv)
{

    if (argc == 2 &&
        (std::strcmp(argv[1], "framebuffer") == 0 || std::strcmp(argv[1], "welcome") == 0)) {

        State expected = State::Off;

        if (!state.compare_exchange_strong(
                expected, State::Starting)) {
            std::puts("Reboot before framebuffer test.");
            return 1;
        }

        framebuffer_test_mode = true;
        kubernetes_welcome_mode = std::strcmp(argv[1], "welcome") == 0;
        hardware_pattern_mode = true;
        dcs_probe_mode = false;

        test_lane_mbps = 1250;
        test_pixel_mhz = 80;

        if (xTaskCreatePinnedToCore(
                task, "dsi_fb_test", 12288,
                nullptr, 3, nullptr, 1) != pdPASS) {
            state = State::Failed;
            return 1;
        }

        return 0;
    }


    if (argc == 2 && std::strcmp(argv[1], "dcs") == 0) {
        State expected = State::Off;

        if (!state.compare_exchange_strong(
                expected, State::Starting)) {
            std::puts("Reboot before running DCS test.");
            return 1;
        }

        test_lane_mbps = 1250;
        test_pixel_mhz = 80;
        hardware_pattern_mode = true;
        dcs_probe_mode = true;

        if (xTaskCreatePinnedToCore(
                task, "dsi_dcs", 12288,
                nullptr, 3, nullptr, 1) != pdPASS) {
            state = State::Failed;
            return 1;
        }

        return 0;
    }


    if ((argc == 2 || argc == 4) &&
        std::strcmp(argv[1], "pattern") == 0) {

        test_lane_mbps = 1250;
        test_pixel_mhz = 80;

        if (argc == 4) {
            long lane = std::strtol(argv[2], nullptr, 10);
            long pixel = std::strtol(argv[3], nullptr, 10);

            if (lane < 480 || lane > 1500 ||
                pixel < 20 || pixel > 80 ||
                lane <= pixel * 8) {
                std::puts("Invalid DSI timing.");
                return 1;
            }

            test_lane_mbps = lane;
            test_pixel_mhz = pixel;
        }

        State expected = State::Off;

        if (!state.compare_exchange_strong(
                expected, State::Starting)) {
            std::puts("Reboot before starting pattern.");
            return 1;
        }

        hardware_pattern_mode = true;

        if (xTaskCreatePinnedToCore(
                task, "dsi_pattern", 12288,
                nullptr, 3, nullptr, 1) != pdPASS) {
            state = State::Failed;
            return 1;
        }

        return 0;
    }


    if ((argc == 3 && std::strcmp(argv[1], "backlight") == 0) ||
        (argc == 2 && std::strcmp(argv[1], "touch") == 0)) {

        if (state.load() != State::Off) {
            std::puts("Reboot before running standalone diagnostics.");
            return 1;
        }

        bool test_light = std::strcmp(argv[1], "backlight") == 0;
        long percent = 0;

        if (test_light) {
            char *end = nullptr;
            percent = std::strtol(argv[2], &end, 10);
            if (end == argv[2] || *end || percent < 0 || percent > 100) {
                std::puts("Brightness must be 0-100.");
                return 1;
            }
        }

        i2c_master_bus_config_t cfg{};
        cfg.i2c_port = I2C_NUM_0;
        cfg.sda_io_num = GPIO_NUM_0;
        cfg.scl_io_num = GPIO_NUM_1;
        cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        cfg.glitch_ignore_cnt = 7;
        cfg.flags.enable_internal_pullup = true;

        i2c_master_bus_handle_t bus{};
        auto err = i2c_new_master_bus(&cfg, &bus);

        if (err != ESP_OK) {
            std::printf("Bus init: %s\n", esp_err_to_name(err));
            return 1;
        }

        if (test_light) {
            i2c_device_config_t dc{};
            dc.dev_addr_length = I2C_ADDR_BIT_LEN_7;
            dc.device_address = 0x45;
            dc.scl_speed_hz = 100000;

            i2c_master_dev_handle_t dev{};
            err = i2c_master_bus_add_device(bus, &dc, &dev);

            if (err == ESP_OK) {
                constexpr uint8_t init[][2] = {
                    {0xC0, 1},
                    {0xC2, 1},
                    {0xAC, 1},
                    {0xAB, 255},
                    {0xAA, 1},
                    {0xAD, 1}
                };

                if (percent > 0) {
                    for (const auto &cmd : init) {
                        err = i2c_master_transmit(
                            dev, cmd, sizeof(cmd), 100);

                        std::printf("Bridge 0x%02X <- 0x%02X: %s\n",
                                    cmd[0], cmd[1],
                                    esp_err_to_name(err));

                        if (err != ESP_OK) break;
                    }

                    if (err == ESP_OK) delay_ms(1000);
                }

                if (err == ESP_OK) {
                    uint8_t cmd[] = {
                        0xAB,
                        static_cast<uint8_t>(255 - 255 * percent / 100)
                    };

                    err = i2c_master_transmit(
                        dev, cmd, sizeof(cmd), 100);

                    std::printf("Backlight %ld%%, PWM=0x%02X: %s\n",
                                percent, cmd[1],
                                esp_err_to_name(err));
                }

                i2c_master_bus_rm_device(dev);
            } else {
                std::printf("Bridge init: %s\n",
                            esp_err_to_name(err));
            }

        } else {
            for (uint8_t addr : {uint8_t{0x14}, uint8_t{0x5D}}) {
                err = i2c_master_probe(bus, addr, 100);

                std::printf("Touch probe 0x%02X: %s\n",
                            addr, esp_err_to_name(err));

                if (err != ESP_OK) continue;

                i2c_device_config_t dc{};
                dc.dev_addr_length = I2C_ADDR_BIT_LEN_7;
                dc.device_address = addr;
                dc.scl_speed_hz = 100000;

                i2c_master_dev_handle_t dev{};
                err = i2c_master_bus_add_device(bus, &dc, &dev);

                if (err != ESP_OK) continue;

                for (uint16_t reg : {
                        uint16_t{0x8140},
                        uint16_t{0x8048},
                        uint16_t{0x814E}}) {

                    uint8_t tx[] = {
                        static_cast<uint8_t>(reg >> 8),
                        static_cast<uint8_t>(reg & 0xFF)
                    };

                    uint8_t rx[4]{};

                    err = i2c_master_transmit_receive(
                        dev, tx, sizeof(tx),
                        rx, sizeof(rx), 100);

                    std::printf("Register 0x%04X: %s",
                                reg, esp_err_to_name(err));

                    if (err == ESP_OK) {
                        std::printf(" |");

                        for (auto b : rx)
                            std::printf(" %02X", b);

                        std::printf(" | ");

                        for (auto b : rx)
                            std::printf("%c",
                                b >= 32 && b <= 126 ? b : '.');
                    }

                    std::printf("\n");
                }

                i2c_master_bus_rm_device(dev);
            }
        }

        i2c_del_master_bus(bus);
        return 0;
    }


    if (argc == 3 && std::strcmp(argv[1], "power") == 0) {
        constexpr gpio_num_t pin = GPIO_NUM_19;

        if (std::strcmp(argv[2], "on") == 0 ||
            std::strcmp(argv[2], "off") == 0) {

            bool enable = std::strcmp(argv[2], "on") == 0;

            gpio_set_level(pin, enable ? 1 : 0);
            gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT);

            std::printf("Display power: %s (GPIO19=%d)\n",
                        enable ? "ON" : "OFF",
                        gpio_get_level(pin));
            return 0;
        }

        if (std::strcmp(argv[2], "status") == 0) {
            std::printf("GPIO19=%d\n", gpio_get_level(pin));
            return 0;
        }
        return 1;
    }


    if (argc == 2 && std::strcmp(argv[1], "scan") == 0) {
        if (state.load() != State::Off) {
            std::puts("Reboot before scanning.");
            return 1;
        }

        i2c_master_bus_config_t cfg{};
        cfg.i2c_port = I2C_NUM_0;
        cfg.sda_io_num = GPIO_NUM_0;
        cfg.scl_io_num = GPIO_NUM_1;
        cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        cfg.glitch_ignore_cnt = 7;
        cfg.flags.enable_internal_pullup = true;

        i2c_master_bus_handle_t bus{};
        auto err = i2c_new_master_bus(&cfg, &bus);

        if (err != ESP_OK) {
            std::printf("Bus init failed: %s\n",
                        esp_err_to_name(err));
            return 1;
        }

        std::puts("Scanning I2C: SDA=GPIO0 SCL=GPIO1");
        unsigned found = 0;
        unsigned timeouts = 0;

        for (int addr = 0x08; addr <= 0x77; ++addr) {
            err = i2c_master_probe(bus, addr, 30);

            if (err == ESP_OK) {
                std::printf("ACK at 0x%02X", addr);

                if (addr == 0x45)
                    std::printf(" - Display bridge");
                if (addr == 0x14 || addr == 0x5D)
                    std::printf(" - Possible GT911 touch");

                std::printf("\n");
                ++found;
            } else if (err == ESP_ERR_TIMEOUT) {
                ++timeouts;
            }
        }

        std::printf("Scan complete: %u devices, %u timeouts\n",
                    found, timeouts);

        i2c_del_master_bus(bus);
        return 0;
    }

    if (argc == 2 && std::strcmp(argv[1], "start") == 0) {
        esp_chip_info_t chip{};
        esp_chip_info(&chip);
        if (chip.revision < 300) {
            std::puts("Waveshare 7E BSP supports P4 v3.x. This is an experimental early-silicon bench test.");
            std::puts("After checking the adapter and panel power, use: display start experimental");
            return 1;
        }
    }
    if ((argc == 2 || (argc == 3 && std::strcmp(argv[2], "experimental") == 0)) &&
        std::strcmp(argv[1], "start") == 0) {
        State expected = State::Off;
        if (!state.compare_exchange_strong(expected, State::Starting)) {
            std::puts("Display already started or attempted. Reboot for another bench attempt.");
            return 1;
        }
        if (xTaskCreatePinnedToCore(task, "waveshare_7e", 12288, nullptr, 3, nullptr, 1) != pdPASS) {
            state = State::Failed;
            stage = "task_allocation";
            last_error = ESP_ERR_NO_MEM;
            return 1;
        }
        return 0;
    }
    if (argc != 1) {
        std::puts("Use display or display start experimental.");
        return 1;
    }
    char fields[340];
    health_fields(fields, sizeof(fields));
    std::printf("{%s}\ninternal_free=%zu external_free=%zu\n", fields + 1,
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}
}
