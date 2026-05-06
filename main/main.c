#include <stdio.h>
#include <string.h>
#include <stdlib.h>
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
#include <nvs.h>

#define WIFI_SSID_MAX_LEN 32
#define WIFI_PASS_MAX_LEN 64

#define LDR_PIN ADC_CHANNEL_6 // GPIO 34
#define LED_RED GPIO_NUM_4
#define LED_GREEN GPIO_NUM_16
#define LED_BLUE GPIO_NUM_17
#define SD_CS GPIO_NUM_5
#define SD_MOSI GPIO_NUM_23
#define SD_MISO GPIO_NUM_19
#define SD_SCK GPIO_NUM_18
#define SPEAKER_PIN GPIO_NUM_26

#define MOUNT_POINT "/sdcard"
#define NVS_NAMESPACE "wifi_creds"

static const char *TAG = "CYD_WebServer";

static httpd_handle_t server = NULL;
static adc_oneshot_unit_handle_t adc1_handle;
static bool sd_card_ok = false;

static char saved_ssid[WIFI_SSID_MAX_LEN] = {0};
static char saved_pass[WIFI_PASS_MAX_LEN] = {0};

void set_led(bool red, bool green, bool blue) {
    gpio_set_level(LED_RED, red ? 0 : 1);
    gpio_set_level(LED_GREEN, green ? 0 : 1);
    gpio_set_level(LED_BLUE, blue ? 0 : 1);
}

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
        .duty = 512,
        .hpoint = 0
    };
    ret = ledc_channel_config(&channel_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LEDC channel config failed: %s", esp_err_to_name(ret));
        vTaskDelete(NULL);
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(100)); // Beep 100ms
    ret = ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    if (ret != ESP_OK) ESP_LOGE(TAG, "LEDC stop failed: %s", esp_err_to_name(ret));
    ledc_timer_rst(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0);
    vTaskDelete(NULL);
}

void beep_speaker() {
    xTaskCreate(beep_speaker_task, "beep_task", 2048, NULL, 5, NULL);
}

void init_gpio() {
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << LED_RED) | (1ULL << LED_GREEN) | (1ULL << LED_BLUE) | (1ULL << SPEAKER_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = 0,
        .pull_down_en = 0,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    set_led(true, false, false); // Red: starting
}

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

static esp_err_t init_sdcard() {
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024
    };
    sdmmc_card_t *card;
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    host.max_freq_khz = SDMMC_FREQ_PROBING;
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = SD_MOSI,
        .miso_io_num = SD_MISO,
        .sclk_io_num = SD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    ESP_LOGI(TAG, "Init SPI bus for SD: MOSI=%d, MISO=%d, SCK=%d, CS=%d", SD_MOSI, SD_MISO, SD_SCK, SD_CS);
    esp_err_t ret = spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = SD_CS;
    slot_config.host_id = SPI2_HOST;
    gpio_config_t cs_conf = {
        .pin_bit_mask = (1ULL << SD_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = 1,
        .pull_down_en = 0,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&cs_conf));

    for (int i = 0; i < 3; i++) {
        ESP_LOGI(TAG, "Mounting SD card attempt %d, freq=%d kHz", i + 1, host.max_freq_khz);
        ret = esp_vfs_fat_sdspi_mount(MOUNT_POINT, &host, &slot_config, &mount_config, &card);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "SD card mounted");
            sd_card_ok = true;
            host.max_freq_khz = SDMMC_FREQ_DEFAULT;
            return ESP_OK;
        }
        ESP_LOGE(TAG, "Mount attempt %d failed: %s", i + 1, esp_err_to_name(ret));
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    return ret;
}

// NVS Wi-Fi Credential Save/Load

static esp_err_t save_wifi_credentials(const char *ssid, const char *pass) {
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) return err;
    err = nvs_set_str(nvs_handle, "ssid", ssid);
    if (err == ESP_OK) err = nvs_set_str(nvs_handle, "pass", pass);
    if (err == ESP_OK) err = nvs_commit(nvs_handle);
    nvs_close(nvs_handle);
    return err;
}

static esp_err_t load_wifi_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len) {
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err != ESP_OK) return err;
    err = nvs_get_str(nvs_handle, "ssid", ssid, &ssid_len);
    if (err == ESP_OK) {
        err = nvs_get_str(nvs_handle, "pass", pass, &pass_len);
    }
    nvs_close(nvs_handle);
    return err;
}

static void clear_wifi_credentials() {
    nvs_handle_t nvs_handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs_handle) == ESP_OK) {
        nvs_erase_all(nvs_handle);
        nvs_commit(nvs_handle);
        nvs_close(nvs_handle);
    }
}

// Wi-Fi Setup Web Page

static const char *wifi_config_html =
    "<!DOCTYPE html><html><head><title>Wi-Fi Setup</title><meta name='viewport' content='width=device-width, initial-scale=1'>"
    "<style>body { font-family: Arial; text-align:center; margin-top:50px; }"
    "input, button { font-size: 18px; margin: 8px; padding: 10px; width: 80%%; max-width: 300px; }"
    "</style></head><body>"
    "<h1>Configure Wi-Fi</h1>"
    "<form method='POST' action='/wifisetup'>"
    "<input type='text' name='ssid' placeholder='SSID' required><br>"
    "<input type='password' name='pass' placeholder='Password'><br>"
    "<button type='submit'>Save</button>"
    "</form></body></html>";

// Parse form data (urlencoded)
static void parse_form_data(char *buf, char *ssid, size_t ssid_len, char *pass, size_t pass_len) {
    char *ssid_start = strstr(buf, "ssid=");
    char *pass_start = strstr(buf, "pass=");
    if (ssid_start) {
        ssid_start += 5;
        char *end = strchr(ssid_start, '&');
        size_t len = end ? (size_t)(end - ssid_start) : strlen(ssid_start);
        if (len >= ssid_len) len = ssid_len - 1;
        strncpy(ssid, ssid_start, len);
        ssid[len] = '\0';
    }
    if (pass_start) {
        pass_start += 5;
        char *end = strchr(pass_start, '&');
        size_t len = end ? (size_t)(end - pass_start) : strlen(pass_start);
        if (len >= pass_len) len = pass_len - 1;
        strncpy(pass, pass_start, len);
        pass[len] = '\0';
    }
}

static esp_err_t wifi_setup_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, wifi_config_html, strlen(wifi_config_html));
    return ESP_OK;
}

static esp_err_t wifi_setup_post_handler(httpd_req_t *req) {
    char content[128];
    int ret = httpd_req_recv(req, content, sizeof(content));
    if (ret <= 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    content[ret] = 0;

    char ssid[WIFI_SSID_MAX_LEN] = {0};
    char pass[WIFI_PASS_MAX_LEN] = {0};
    parse_form_data(content, ssid, sizeof(ssid), pass, sizeof(pass));

    ESP_LOGI(TAG, "Saving Wi-Fi credentials SSID=%s", ssid);

    if (save_wifi_credentials(ssid, pass) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    // Respond and reboot
    const char *resp = "<html><body><h2>Saved! Rebooting...</h2></body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, resp, strlen(resp));

    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();

    return ESP_OK;
}

static httpd_uri_t wifi_setup_get_uri = {
    .uri = "/wifisetup",
    .method = HTTP_GET,
    .handler = wifi_setup_get_handler,
    .user_ctx = NULL
};
static httpd_uri_t wifi_setup_post_uri = {
    .uri = "/wifisetup",
    .method = HTTP_POST,
    .handler = wifi_setup_post_handler,
    .user_ctx = NULL
};

// File Upload Page & Handler

static const char *file_upload_html =
    "<!DOCTYPE html><html><head><title>Upload File</title><meta name='viewport' content='width=device-width, initial-scale=1'>"
    "<style>body { font-family: Arial; text-align:center; margin-top:50px; }"
    "input, button { font-size: 18px; margin: 8px; padding: 10px; width: 80%%; max-width: 300px; }"
    "</style></head><body>"
    "<h1>Upload File to SD Card</h1>"
    "<form method='POST' action='/upload' enctype='multipart/form-data'>"
    "<input type='file' name='file' required><br>"
    "<button type='submit'>Upload</button>"
    "</form></body></html>";

static esp_err_t upload_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, file_upload_html, strlen(file_upload_html));
    return ESP_OK;
}

#define MAX_UPLOAD_FILEPATH 128

static esp_err_t upload_post_handler(httpd_req_t *req) {
    esp_err_t ret;
    char filename[MAX_UPLOAD_FILEPATH] = {0};
    FILE *f = NULL;
    int remaining = req->content_len;

    // Get boundary from content-type header
    char boundary[64] = {0};
    char ct[128] = {0};
    
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct)) != ESP_OK ||
        sscanf(ct, "multipart/form-data; boundary=%63s", boundary) != 1) {
        ESP_LOGE(TAG, "No boundary in content-type");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Upload with boundary: %s", boundary);

    // Read entire POST into buffer (for simplicity)
    char *buf = malloc(remaining + 1);
    if (!buf) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int received = 0;
    while (remaining > 0) {
        ret = httpd_req_recv(req, buf + received, remaining);
        if (ret <= 0) {
            free(buf);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        remaining -= ret;
        received += ret;
    }
    buf[received] = 0;

    // Find filename in buffer: Content-Disposition: form-data; name="file"; filename="xyz"
    char *fname_start = strstr(buf, "filename=\"");
    if (!fname_start) {
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    fname_start += 10;
    char *fname_end = strchr(fname_start, '"');
    if (!fname_end) {
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    size_t fn_len = fname_end - fname_start;
    if (fn_len >= sizeof(filename)) fn_len = sizeof(filename) - 1;
    strncpy(filename, fname_start, fn_len);
    filename[fn_len] = 0;

    ESP_LOGI(TAG, "Uploading file: %s", filename);

    // Find start of file data after double \r\n\r\n after headers
    char *data_start = strstr(fname_end, "\r\n\r\n");
    if (!data_start) {
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    data_start += 4;

    // Find boundary at end of file data
    char boundary_prefix[80];
    snprintf(boundary_prefix, sizeof(boundary_prefix), "\r\n--%s", boundary);
    char *data_end = strstr(data_start, boundary_prefix);
    if (!data_end) {
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    size_t data_len = (size_t)(data_end - data_start);

    // Write file to SD card
    char filepath[MAX_UPLOAD_FILEPATH + 10];
    snprintf(filepath, sizeof(filepath), MOUNT_POINT "/%s", filename);
    f = fopen(filepath, "wb");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open file for writing: %s", filepath);
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    size_t written = fwrite(data_start, 1, data_len, f);
    fclose(f);
    free(buf);

    if (written != data_len) {
        ESP_LOGE(TAG, "Failed to write full file");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    const char *resp = "<html><body><h2>Upload successful!</h2><a href='/'>Go back</a></body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, resp, strlen(resp));

    return ESP_OK;
}

static httpd_uri_t upload_get_uri = {
    .uri = "/upload",
    .method = HTTP_GET,
    .handler = upload_get_handler,
    .user_ctx = NULL
};
static httpd_uri_t upload_post_uri = {
    .uri = "/upload",
    .method = HTTP_POST,
    .handler = upload_post_handler,
    .user_ctx = NULL
};

// Existing Handlers from before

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
             "<p><a href='/upload'>Upload File</a></p>"
             "</body></html>",
             sd_card_ok ? "File not found on SD card!" : "SD card not available!",
             ldr_value);
    httpd_resp_send(req, html, strlen(html));
    return ESP_OK;
}

static esp_err_t serve_file(httpd_req_t *req) {
    set_led(false, false, true); // Blue: client request
    beep_speaker();
    char path[1024];
    if (!sd_card_ok) {
        ESP_LOGI(TAG, "SD card not available, fallback");
        httpd_resp_set_status(req, "503 Service Unavailable");
        return send_fallback_html(req);
    }
    if (strcmp(req->uri, "/") == 0) {
        snprintf(path, sizeof(path), "%s/index.html", MOUNT_POINT);
    } else if (strcmp(req->uri, "/upload") == 0) {
        // Redirect GET to upload page handled separately
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/upload");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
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
        httpd_resp_send_chunk(req, NULL, 0);
    } else {
        ESP_LOGI(TAG, "File not found: %s", path);
        httpd_resp_set_status(req, "404 Not Found");
        send_fallback_html(req);
    }
    set_led(false, true, false); // Green: server running
    return ESP_OK;
}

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

static httpd_handle_t start_webserver(bool ap_mode) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    httpd_handle_t server;

    if (httpd_start(&server, &config) == ESP_OK) {
        if (ap_mode) {
            // Register only Wi-Fi setup page handlers
            httpd_register_uri_handler(server, &wifi_setup_get_uri);
            httpd_register_uri_handler(server, &wifi_setup_post_uri);
        } else {
            // Normal mode - serve files, LEDs, upload, etc
            httpd_uri_t root = {
                .uri = "/",
                .method = HTTP_GET,
                .handler = serve_file,
                .user_ctx = NULL
            };
            httpd_register_uri_handler(server, &root);

            httpd_register_uri_handler(server, &upload_get_uri);
            httpd_register_uri_handler(server, &upload_post_uri);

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
    }
    return server;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        set_led(true, false, false);
        ESP_LOGI(TAG, "Disconnected. Reconnecting...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        set_led(false, true, false);
        if (server == NULL) {
            server = start_webserver(false);
        }
    }
}

static bool connect_wifi_sta(const char *ssid, const char *pass) {
    if (ssid == NULL || strlen(ssid) == 0) {
        ESP_LOGW(TAG, "No SSID configured");
        return false;
    }

    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t any_id_handler;
    esp_event_handler_instance_t got_ip_handler;

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                        &wifi_event_handler, NULL, &any_id_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                        &wifi_event_handler, NULL, &got_ip_handler));

    wifi_config_t wifi_config = { 0 };
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strncpy((char *)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Wait for connection (up to 10 seconds)
    int retry = 0;
    while (retry < 20) {
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            ESP_LOGI(TAG, "Connected to AP");
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        retry++;
    }

    ESP_LOGW(TAG, "Failed to connect to AP");
    return false;
}

static void start_wifi_ap() {
    ESP_LOGI(TAG, "Starting AP mode for Wi-Fi setup");
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t ap_config = { 0 };
    strcpy((char *)ap_config.ap.ssid, "CYD_Setup");
    ap_config.ap.ssid_len = strlen("CYD_Setup");
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    set_led(true, false, true); // Purple LED = AP mode
    server = start_webserver(true);
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    init_gpio();
    init_adc();

    sd_card_ok = (init_sdcard() == ESP_OK);
    if (!sd_card_ok) {
        ESP_LOGE(TAG, "SD card init failed");
        set_led(true, false, false);
    } else {
        set_led(false, true, false);
    }

    // Try loading Wi-Fi creds from NVS and connect in STA mode
    if (load_wifi_credentials(saved_ssid, sizeof(saved_ssid), saved_pass, sizeof(saved_pass)) == ESP_OK) {
        ESP_LOGI(TAG, "Loaded Wi-Fi credentials: SSID=%s", saved_ssid);
        if (!connect_wifi_sta(saved_ssid, saved_pass)) {
            ESP_LOGW(TAG, "Failed to connect Wi-Fi with saved credentials");
            start_wifi_ap();
        }
    } else {
        ESP_LOGI(TAG, "No saved Wi-Fi credentials found");
        start_wifi_ap();
    }
}
