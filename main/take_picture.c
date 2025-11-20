#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include <sys/param.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

// support IDF 5.x
#ifndef portTICK_RATE_MS
#define portTICK_RATE_MS portTICK_PERIOD_MS
#endif

#include "esp_camera.h"
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <nvs_flash.h>
#include <sys/param.h>
#include "esp_http_server.h"
#include "esp_heap_caps.h"

// ======================= CONFIGURATION & GLOBAL VARIABLES =======================

// Your Wi-Fi credentials
#define WIFI_SSID       "AnyGuest WiFi"
#define WIFI_PASS       "PrettyFlyForAWiFi!x"

#define BOARD_ESP32S3_WROOM 1


static const char *TAG = "CAMERA_WEB_SERVER";
httpd_handle_t stream_httpd = NULL;
#include "camera_pinout.h"

#if ESP_CAMERA_SUPPORTED
static camera_config_t camera_config = {
    .pin_pwdn = CAM_PIN_PWDN,
    .pin_reset = CAM_PIN_RESET,
    .pin_xclk = CAM_PIN_XCLK,
    .pin_sccb_sda = CAM_PIN_SIOD,
    .pin_sccb_scl = CAM_PIN_SIOC,

    .pin_d7 = CAM_PIN_D7,
    .pin_d6 = CAM_PIN_D6,
    .pin_d5 = CAM_PIN_D5,
    .pin_d4 = CAM_PIN_D4,
    .pin_d3 = CAM_PIN_D3,
    .pin_d2 = CAM_PIN_D2,
    .pin_d1 = CAM_PIN_D1,
    .pin_d0 = CAM_PIN_D0,
    .pin_vsync = CAM_PIN_VSYNC,
    .pin_href = CAM_PIN_HREF,
    .pin_pclk = CAM_PIN_PCLK,

    .xclk_freq_hz = 20000000,
    .ledc_timer = LEDC_TIMER_0,
    .ledc_channel = LEDC_CHANNEL_0,

    .pixel_format = PIXFORMAT_RGB565,
    .frame_size = FRAMESIZE_QVGA,
    .jpeg_quality = 30,
    .fb_count = 1,
    .fb_location = CAMERA_FB_IN_PSRAM,
    .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
};

// FreeRTOS Event Group for Wi-Fi synchronization
static EventGroupHandle_t wifi_event_group;
const int WIFI_CONNECTED_BIT = BIT0;
const int WIFI_FAIL_BIT = BIT1;

// ========================== WIFI & EVENT HANDLERS ===========================

static void event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
        ESP_LOGI(TAG, "Connect failed. Retrying...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupClearBits(wifi_event_group, WIFI_FAIL_BIT);
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

void wifi_init(void) {
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL));

    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
            .scan_method = WIFI_FAST_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
            .threshold.rssi = -127,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Waiting for Wi-Fi connection...");

    // Blocking wait for connection or timeout
    EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE, // Don't clear bits
            pdFALSE, // Wait for either bit
            pdMS_TO_TICKS(15000)); // Timeout after 15 seconds

    // Check Result
    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Wi-Fi connected successfully.");
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGE(TAG, "Failed to connect to Wi-Fi. Check credentials.");
    } else {
        ESP_LOGE(TAG, "Wi-Fi connection timed out!");
    }

    // Cleanup Event Handlers and Group
    ESP_ERROR_CHECK(esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler));
    ESP_ERROR_CHECK(esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler));
    vEventGroupDelete(wifi_event_group);
}

// ============================= MJPEG STREAM HANDLER ==============================

#define PART_BOUNDARY "123456789000000000000987654321"
static const char* _STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* _STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char* _STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

esp_err_t camera_stream_handler(httpd_req_t *req){
    camera_fb_t * fb = NULL;
    esp_err_t res = ESP_OK;

    uint8_t * jpeg_ptr = NULL;
    size_t jpeg_len = 0;

    bool converted = false;

    char * part_buf[64];

    res = httpd_resp_set_type(req, _STREAM_CONTENT_TYPE);
    if(res != ESP_OK){
        return res;
    }

    while(1)
    {
        fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGE(TAG, "Camera capture failed");
            res = ESP_FAIL;
        } else {
            // Check if frame is already JPEG (if .pixel_format = PIXFORMAT_JPEG)
            if(fb->format == PIXFORMAT_JPEG) {
                jpeg_ptr = fb->buf;
                jpeg_len = fb->len;
            }
            // If not JPEG, convert it (assuming frame2jpg is available)
            else if(!frame2jpg(fb, camera_config.jpeg_quality, &jpeg_ptr, &jpeg_len)){
                ESP_LOGE(TAG, "JPEG conversion failed");
                res = ESP_FAIL;
            }
        }
        // Return the original frame buffer NOW, as we have the JPEG pointer (if conversion was needed)
        if(fb){
            esp_camera_fb_return(fb);
            fb = NULL;
        }

        if(res == ESP_OK){
            // 2. Send the boundary and image metadata
            res = httpd_resp_send_chunk(req, _STREAM_BOUNDARY, strlen(_STREAM_BOUNDARY));
        }

        if(res == ESP_OK){
            // 3. Send the image part header (Content-Length)
            size_t hlen = snprintf((char *)part_buf, 64, _STREAM_PART, jpeg_len);
            res = httpd_resp_send_chunk(req, (const char *)part_buf, hlen);
        }

        if(res == ESP_OK){
            // 4. Send the raw JPEG image data
            res = httpd_resp_send_chunk(req, (const char *)jpeg_ptr, jpeg_len);
            converted = true;
        }

        if (converted == true && jpeg_ptr != NULL) {
            free(jpeg_ptr);
        }
        // Reset pointers regardless of outcome for next loop
        jpeg_ptr = NULL;
        jpeg_len = 0;


        if(res != ESP_OK){
            ESP_LOGW(TAG, "Chunk send failed, continuing: %d", res);
            res = ESP_OK;
            // break; // Exit the loop on client disconnect or error
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    // Client disconnected or error occurred
    return res;
}

// =============================== HTTP SERVER =================================

httpd_handle_t start_webserver(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.stack_size = 8192;
    config.core_id = 1;

    // URI handler for the streaming endpoint
    httpd_uri_t stream_uri = {
        .uri       = "/stream",
        .method    = HTTP_GET,
        .handler   = camera_stream_handler,
        .user_ctx  = NULL
    };

    ESP_LOGI(TAG, "Starting web server on port: '%d'", config.server_port);
    if (httpd_start(&stream_httpd, &config) == ESP_OK) {
        httpd_register_uri_handler(stream_httpd, &stream_uri);
    } else {
        ESP_LOGE(TAG, "Error starting web server!");
    }
    return stream_httpd;
}

// =========================== CAMERA INITIALIZATION ===========================

static esp_err_t init_camera(void)
{
    esp_err_t err = esp_camera_init(&camera_config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Camera Init Failed (Error 0x%x)", err);
        return err;
    }

    // Set camera settings after successful initialization
    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        // Set JPEG format (if not done in config)
        s->set_quality(s, camera_config.jpeg_quality);
    }

    ESP_LOGI(TAG, "Camera Initialized successfully.");
    return ESP_OK;
}
#endif

// ================================== MAIN APP =================================

void app_main(void)
{
    // 1. Initialize Wi-Fi and block until connection is established
    wifi_init();

    #if ESP_CAMERA_SUPPORTED
    // 2. Initialize Camera
    if(ESP_OK != init_camera()) {
        ESP_LOGE(TAG, "Fatal: Cannot continue without camera.");
        return;
    }

    // 3. Start Web Server
    start_webserver();

    // Log free memory for debugging
    ESP_LOGI(TAG, "Free DRAM: %d bytes, Free PSRAM: %d bytes",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    // 4. Main Task Loop (prevents app_main from returning)
    while(1)
    {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }

    #else
    ESP_LOGE(TAG, "Camera support is not available for this chip");
    return;
    #endif
}