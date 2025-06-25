#include <stdio.h>
#include <string.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include <esp_http_server.h>
#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <driver/spi_master.h>
#include <sdmmc_cmd.h>
#include <esp_vfs_fat.h>
#include <driver/ledc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Wi-Fi credentials
#define WIFI_SSID "demo ssid"
#define WIFI_PASS "demo password"

// Pin definitions for CYD
#define LDR_PIN ADC_CHANNEL_6 // GPIO 34
#define LED_RED GPIO_NUM_4
#define LED_GREEN GPIO_NUM_16
#define LED_BLUE GPIO_NUM_17
#define SD_CS GPIO_NUM_5
#define SD_MOSI GPIO_NUM_23
#define SD_MISO GPIO_NUM_19
#define SD_SCK GPIO_NUM_18
#define SPEAKER_PIN GPIO_NUM_26

// SD card mount point
#define MOUNT_POINT "/sdcard"

// Logging tag
static const char *TAG = "CYD_WebServer";

// HTTP server handle
static httpd_handle_t server = NULL;

// ADC handle for LDR
static adc_oneshot_unit_handle_t adc1_handle;

// SD card status
static bool sd_card_ok = false;

// Set RGB LED (inverted logic: LOW = ON)
void set_led(bool red, bool green, bool blue) {
    gpio_set_level(LED_RED, red ? 0 : 1);
    gpio_set_level(LED_GREEN, green ? 0 : 1);
    gpio_set_level(LED_BLUE, blue ? 0 : 1);
}

// Beep speaker (simple square wave)
static void beep_speaker_task(void *arg) {
    esp_err_t ret;
    ledc_timer_config_t timer_conf = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 1000,
        .clk_cfg = LEDC_AUTO_CLK
    };
    ret = ledc_timer_config(&timer_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LEDC timer config failed: %s", esp_err_to_name(ret));
        vTaskDelete(NULL);
        return;
    }

    ledc_channel_config_t channel_conf = {
        .gpio_num = SPEAKER_PIN,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 512, // 50% duty cycle
        .hpoint = 0
    };
    ret = ledc_channel_config(&channel_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LEDC channel config failed: %s", esp_err_to_name(ret));
        vTaskDelete(NULL);
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(100)); // Beep for 100ms

    ret = ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LEDC stop failed: %s", esp_err_to_name(ret));
    }
    ledc_timer_rst(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0);
    ESP_LOGI(TAG, "Speaker beep completed");
    vTaskDelete(NULL);
}

void beep_speaker() {
    xTaskCreate(beep_speaker_task, "beep_task", 2048, NULL, 5, NULL);
}

// Initialize GPIOs
void init_gpio() {
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << LED_RED) | (1ULL << LED_GREEN) | (1ULL << LED_BLUE) | (1ULL << SPEAKER_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = 0,
        .pull_down_en = 0,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    set_led(true, false, false); // Red: Starting
}

// Initialize ADC for LDR
void init_adc() {
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config, &adc1_handle));

    adc_oneshot_chan_cfg_t config = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc1_handle, LDR_PIN, &config));
}

// Initialize SD card with retries
static esp_err_t init_sdcard() {
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024
    };
    sdmmc_card_t *card;
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST; // Use VSPI
    host.max_freq_khz = SDMMC_FREQ_PROBING; // Start with low speed (400 kHz)
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = SD_MOSI,
        .miso_io_num = SD_MISO,
        .sclk_io_num = SD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    ESP_LOGI(TAG, "Initializing SPI bus (VSPI) for SD card: MOSI=%d, MISO=%d, SCK=%d, CS=%d",
             SD_MOSI, SD_MISO, SD_SCK, SD_CS);
    esp_err_t ret = spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = SD_CS;
    slot_config.host_id = SPI2_HOST;
    // Enable pull-up on CS
    gpio_config_t cs_conf = {
        .pin_bit_mask = (1ULL << SD_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = 1,
        .pull_down_en = 0,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&cs_conf));

    for (int i = 0; i < 3; i++) {
        ESP_LOGI(TAG, "Attempting SD card mount, try %d, freq=%d kHz", i + 1, host.max_freq_khz);
        ret = esp_vfs_fat_sdspi_mount(MOUNT_POINT, &host, &slot_config, &mount_config, &card);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "SD card initialized successfully");
            sd_card_ok = true;
            // Increase speed after successful init
            host.max_freq_khz = SDMMC_FREQ_DEFAULT; // 20 MHz
            return ESP_OK;
        }
        ESP_LOGE(TAG, "SD card init attempt %d failed: %s", i + 1, esp_err_to_name(ret));
        vTaskDelay(pdMS_TO_TICKS(500)); // Wait 500ms before retry
    }
    return ret;
}

// Fallback HTML
static esp_err_t send_fallback_html(httpd_req_t *req) {
    char html[1024];
    int ldr_value;
    esp_err_t ret = adc_oneshot_read(adc1_handle, LDR_PIN, &ldr_value);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LDR read failed: %s", esp_err_to_name(ret));
        ldr_value = -1;
    }
    snprintf(html, sizeof(html),
             "<!DOCTYPE html><html><head>"
             "<title>CYD Web Server</title>"
             "<meta name='viewport' content='width=device-width, initial-scale=1'>"
             "<style>body { font-family: Arial; text-align: center; }"
             "button { padding: 10px 20px; margin: 5px; font-size: 16px; }</style>"
             "</head><body>"
             "<h1>CYD Web Server</h1>"
             "<p>%s</p>"
             "<p>LDR Reading: %d</p>"
             "<p><a href='/red'><button>Red ON</button></a>"
             "<a href='/redoff'><button>Red OFF</button></a></p>"
             "<p><a href='/green'><button>Green ON</button></a>"
             "<a href='/greenoff'><button>Green OFF</button></a></p>"
             "<p><a href='/blue'><button>Blue ON</button></a>"
             "<a href='/blueoff'><button>Blue OFF</button></a></p>"
             "</body></html>",
             sd_card_ok ? "File not found on SD card!" : "SD card not available!",
             ldr_value);
    httpd_resp_send(req, html, strlen(html));
    return ESP_OK;
}

// Serve file from SD card
static esp_err_t serve_file(httpd_req_t *req) {
    set_led(false, false, true); // Blue: Client request
    beep_speaker(); // Beep on request
    char path[1024];
    if (!sd_card_ok) {
        ESP_LOGI(TAG, "SD card not available, serving fallback");
        httpd_resp_set_status(req, "503 Service Unavailable");
        return send_fallback_html(req);
    }
    if (strcmp(req->uri, "/") == 0) {
        snprintf(path, sizeof(path), "%s/index.html", MOUNT_POINT);
    } else {
        size_t mount_len = strlen(MOUNT_POINT);
        size_t uri_len = strlen(req->uri);
        if (mount_len + uri_len + 1 > sizeof(path)) {
            ESP_LOGE(TAG, "URI too long: %s", req->uri);
            httpd_resp_set_status(req, "414 URI Too Long");
            httpd_resp_send(req, NULL, 0);
            return ESP_OK;
        }
        snprintf(path, sizeof(path), "%s%s", MOUNT_POINT, req->uri);
    }

    const char *content_type = "text/plain";
    if (strstr(path, ".html")) content_type = "text/html";
    else if (strstr(path, ".css")) content_type = "text/css";
    else if (strstr(path, ".js")) content_type = "application/javascript";
    else if (strstr(path, ".png")) content_type = "image/png";
    else if (strstr(path, ".jpg")) content_type = "image/jpeg";

    FILE *file = fopen(path, "r");
    if (file) {
        char buf[512];
        size_t len;
        httpd_resp_set_type(req, content_type);
        while ((len = fread(buf, 1, sizeof(buf), file)) > 0) {
            httpd_resp_send_chunk(req, buf, len);
        }
        fclose(file);
        httpd_resp_send_chunk(req, NULL, 0); // End response
    } else {
        ESP_LOGI(TAG, "File not found: %s", path);
        httpd_resp_set_status(req, "404 Not Found");
        send_fallback_html(req);
    }
    set_led(false, true, false); // Green: Server running
    return ESP_OK;
}

// LED control handlers
static esp_err_t led_red_handler(httpd_req_t *req) {
    set_led(true, false, false);
    return serve_file(req);
}
static esp_err_t led_red_off_handler(httpd_req_t *req) {
    set_led(false, false, false);
    return serve_file(req);
}
static esp_err_t led_green_handler(httpd_req_t *req) {
    set_led(false, true, false);
    return serve_file(req);
}
static esp_err_t led_green_off_handler(httpd_req_t *req) {
    set_led(false, false, false);
    return serve_file(req);
}
static esp_err_t led_blue_handler(httpd_req_t *req) {
    set_led(false, false, true);
    return serve_file(req);
}
static esp_err_t led_blue_off_handler(httpd_req_t *req) {
    set_led(false, false, false);
    return serve_file(req);
}

// Start HTTP server
static httpd_handle_t start_webserver(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192; // Increase stack size
    httpd_handle_t server;

    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root = {
            .uri = "/",
            .method = HTTP_GET,
            .handler = serve_file,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &root);

        httpd_uri_t red = { .uri = "/red", .method = HTTP_GET, .handler = led_red_handler };
        httpd_uri_t red_off = { .uri = "/redoff", .method = HTTP_GET, .handler = led_red_off_handler };
        httpd_uri_t green = { .uri = "/green", .method = HTTP_GET, .handler = led_green_handler };
        httpd_uri_t green_off = { .uri = "/greenoff", .method = HTTP_GET, .handler = led_green_off_handler };
        httpd_uri_t blue = { .uri = "/blue", .method = HTTP_GET, .handler = led_blue_handler };
        httpd_uri_t blue_off = { .uri = "/blueoff", .method = HTTP_GET, .handler = led_blue_off_handler };

        httpd_register_uri_handler(server, &red);
        httpd_register_uri_handler(server, &red_off);
        httpd_register_uri_handler(server, &green);
        httpd_register_uri_handler(server, &green_off);
        httpd_register_uri_handler(server, &blue);
        httpd_register_uri_handler(server, &blue_off);

        httpd_uri_t not_found = {
            .uri = "/*",
            .method = HTTP_GET,
            .handler = serve_file,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &not_found);
    }
    return server;
}

// Wi-Fi event handler
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        set_led(true, false, false); // Red: Disconnected
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        set_led(false, true, false); // Green: Connected
        server = start_webserver();
    }
}

// Initialize Wi-Fi
static void init_wifi() {
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &instance_any_id);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &instance_got_ip);

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_start();
}

void app_main(void) {
    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Initialize hardware
    init_gpio();
    init_adc();
    sd_card_ok = (init_sdcard() == ESP_OK);
    if (!sd_card_ok) {
        ESP_LOGE(TAG, "SD card init failed, continuing without SD card");
        set_led(true, false, false); // Red: SD error
    } else {
        set_led(false, true, false); // Green: SD OK
    }

    // Initialize Wi-Fi
    init_wifi();
}
