#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/lcd_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "lamp_controller.h"
#include "led/single_led.h"

#include "audio/audio_codec.h"
#include <string>
#include <algorithm>

#include <esp_log.h>
#include <cJSON.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <driver/spi_common.h>

#if defined(LCD_TYPE_ILI9341_SERIAL)
#include "esp_lcd_ili9341.h"
#endif

#if defined(LCD_TYPE_GC9A01_SERIAL)
#include "esp_lcd_gc9a01.h"
static const gc9a01_lcd_init_cmd_t gc9107_lcd_init_cmds[] = {
    {0xfe, (uint8_t[]){0x00}, 0, 0},
    {0xef, (uint8_t[]){0x00}, 0, 0},
    {0xb0, (uint8_t[]){0xc0}, 1, 0},
    {0xb1, (uint8_t[]){0x80}, 1, 0},
    {0xb2, (uint8_t[]){0x27}, 1, 0},
    {0xb3, (uint8_t[]){0x13}, 1, 0},
    {0xb6, (uint8_t[]){0x19}, 1, 0},
    {0xb7, (uint8_t[]){0x05}, 1, 0},
    {0xac, (uint8_t[]){0xc8}, 1, 0},
    {0xab, (uint8_t[]){0x0f}, 1, 0},
    {0x3a, (uint8_t[]){0x05}, 1, 0},
    {0xb4, (uint8_t[]){0x04}, 1, 0},
    {0xa8, (uint8_t[]){0x08}, 1, 0},
    {0xb8, (uint8_t[]){0x08}, 1, 0},
    {0xea, (uint8_t[]){0x02}, 1, 0},
    {0xe8, (uint8_t[]){0x2A}, 1, 0},
    {0xe9, (uint8_t[]){0x47}, 1, 0},
    {0xe7, (uint8_t[]){0x5f}, 1, 0},
    {0xc6, (uint8_t[]){0x21}, 1, 0},
    {0xc7, (uint8_t[]){0x15}, 1, 0},
    {0xf0, (uint8_t[]){0x1D,0x38,0x09,0x4D,0x92,0x2F,0x35,0x52,0x1E,0x0C,0x04,0x12,0x14,0x1f}, 14, 0},
    {0xf1, (uint8_t[]){0x16,0x40,0x1C,0x54,0xA9,0x2D,0x2E,0x56,0x10,0x0D,0x0C,0x1A,0x14,0x1E}, 14, 0},
    {0xf4, (uint8_t[]){0x00, 0x00, 0xFF}, 3, 0},
    {0xba, (uint8_t[]){0xFF, 0xFF}, 2, 0},
};
#endif

#define TAG "CompactWifiBoardLCD"

class CompactWifiBoardLCD : public WifiBoard {
private:
    Button boot_button_;
    LcdDisplay* display_;

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_CLK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeLcdDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = DISPLAY_RGB_ORDER;
        panel_config.bits_per_pixel = 16;
#if defined(LCD_TYPE_ILI9341_SERIAL)
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));
#elif defined(LCD_TYPE_GC9A01_SERIAL)
        ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(panel_io, &panel_config, &panel));
        gc9a01_vendor_config_t gc9107_vendor_config = {
            .init_cmds = gc9107_lcd_init_cmds,
            .init_cmds_size = sizeof(gc9107_lcd_init_cmds) / sizeof(gc9a01_lcd_init_cmd_t),
        };
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));
#endif
        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
#ifdef LCD_TYPE_GC9A01_SERIAL
        panel_config.vendor_config = &gc9107_vendor_config;
#endif
        display_ = new SpiLcdDisplay(panel_io, panel,
                                    DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
    }

    // InitializeTools 必须在类内部定义
    void InitializeTools() {
        auto& mcp_server = McpServer::GetInstance();

        static LampController lamp(LAMP_GPIO);

        mcp_server.AddTool(
            "self.audio.play_url",
            "Play an audio stream from a given URL on the device's speaker.",
            PropertyList({
                Property("url", kPropertyTypeString),
                Property("title", kPropertyTypeString),
                Property("artist", kPropertyTypeString, std::string("")),
                // JSON array: [{"start_ms":0,"duration_ms":2000,"text":"..."}]
                Property("subtitles", kPropertyTypeString, std::string("[]"))
            }),
           [this](const PropertyList& properties) -> ReturnValue {
                std::string url = properties["url"].value<std::string>();
                std::string title = properties["title"].value<std::string>();
                std::string artist = properties["artist"].value<std::string>();
                std::string subtitles_json = properties["subtitles"].value<std::string>();

                if (title.empty()) {
                    title = "正在播放音樂";
                }

                ESP_LOGI(TAG, "Play URL received: %s", url.c_str());

                if (url.empty()) {
                    ESP_LOGW(TAG, "Empty URL, reject playback");
                 return false;
                }

                auto& app = Application::GetInstance();
                auto& audio_service = app.GetAudioService();

                // Parse the optional subtitle JSON supplied by the Docker/MCP server.
                // Invalid subtitle data is ignored; audio playback remains unaffected.
                std::vector<UrlMusicSubtitle> subtitles;
                cJSON* subtitle_root = cJSON_Parse(subtitles_json.c_str());
                if (cJSON_IsArray(subtitle_root)) {
                    cJSON* item = nullptr;
                    cJSON_ArrayForEach(item, subtitle_root) {
                        cJSON* start = cJSON_GetObjectItemCaseSensitive(item, "start_ms");
                        cJSON* duration = cJSON_GetObjectItemCaseSensitive(item, "duration_ms");
                        cJSON* text = cJSON_GetObjectItemCaseSensitive(item, "text");
                        if (!cJSON_IsNumber(start) || !cJSON_IsString(text) || text->valuestring == nullptr) {
                            continue;
                        }
                        UrlMusicSubtitle subtitle;
                        subtitle.start_ms = static_cast<uint32_t>(std::max(0.0, start->valuedouble));
                        subtitle.duration_ms = cJSON_IsNumber(duration)
                            ? static_cast<uint32_t>(std::max(0.0, duration->valuedouble)) : 0;
                        subtitle.text = text->valuestring;
                        if (!subtitle.text.empty()) {
                            subtitles.push_back(std::move(subtitle));
                        }
                    }
                } else if (!subtitles_json.empty() && subtitles_json != "[]") {
                    ESP_LOGW(TAG, "Invalid YouTube subtitles JSON; using title/artist fallback");
                }
                if (subtitle_root != nullptr) {
                    cJSON_Delete(subtitle_root);
                }
                // 確認 URL 解碼工作確實建立成功；字幕與新播放世代原子性綁定。
                if (!audio_service.PlayUrl(url, std::move(subtitles))) {
                    ESP_LOGE(TAG, "PlayUrl failed, reject MCP request");
                    return false;
                }

                // 顯示目前播放的歌曲名稱
                auto* display = Board::GetInstance().GetDisplay();

                if (display != nullptr) {
                    std::string display_title = "♫ " + title;
                    if (!artist.empty()) {
                        display_title += " - " + artist;
                    }
                    display->SetChatMessage("system", display_title.c_str());
                }

                ESP_LOGI(TAG, "Music title: %s, artist: %s", title.c_str(), artist.c_str());

                // 標記這次播放的確認語音需要結束對話
                app.MarkYoutubePlayReplyPending();

                ESP_LOGI(TAG, "YouTube play reply pending");
                return true;
                }
        );
        ESP_LOGI(TAG, "MCP tool 'self.audio.play_url' registered.");
    }

public:
    CompactWifiBoardLCD() :
        boot_button_(BOOT_BUTTON_GPIO) {
        InitializeSpi();
        InitializeLcdDisplay();
        InitializeButtons();
        InitializeTools();
        if (DISPLAY_BACKLIGHT_PIN != GPIO_NUM_NC) {
            GetBacklight()->RestoreBrightness();
        }
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT,
            AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        if (DISPLAY_BACKLIGHT_PIN != GPIO_NUM_NC) {
            static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
            return &backlight;
        }
        return nullptr;
    }
};

DECLARE_BOARD(CompactWifiBoardLCD);