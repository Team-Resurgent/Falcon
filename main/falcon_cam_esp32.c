// Falcon -- plain-ESP32 build (Freenove ESP32-WROVER / ESP32-CAM style boards).
//
// The original ESP32 has no USB-OTG, so it cannot be the Xbox Video Camera; that
// is the ESP32-S3 build (falcon_main.c). This build instead brings up the on-board
// OV2640 and captures JPEG frames, as a camera *source* (e.g. to feed an S3 later).
// For now it logs capture stats on UART0 so the camera + PSRAM path can be verified.
#include "esp_log.h"
#include "esp_camera.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#if defined(CONFIG_FALCON_WIFI_LOG)
#include "wifi_log.h"
#endif

static const char *TAG = "falcon-cam";

// Freenove ESP32-WROVER camera pin map (OV2640).
#define CAM_PIN_PWDN   -1
#define CAM_PIN_RESET  -1
#define CAM_PIN_XCLK   21
#define CAM_PIN_SIOD   26
#define CAM_PIN_SIOC   27
#define CAM_PIN_D7     35
#define CAM_PIN_D6     34
#define CAM_PIN_D5     39
#define CAM_PIN_D4     36
#define CAM_PIN_D3     19
#define CAM_PIN_D2     18
#define CAM_PIN_D1      5
#define CAM_PIN_D0      4
#define CAM_PIN_VSYNC  25
#define CAM_PIN_HREF   23
#define CAM_PIN_PCLK   22

static esp_err_t cam_init(void) {
    camera_config_t cfg = {
        .pin_pwdn = CAM_PIN_PWDN, .pin_reset = CAM_PIN_RESET,
        .pin_xclk = CAM_PIN_XCLK,
        .pin_sccb_sda = CAM_PIN_SIOD, .pin_sccb_scl = CAM_PIN_SIOC,
        .pin_d7 = CAM_PIN_D7, .pin_d6 = CAM_PIN_D6, .pin_d5 = CAM_PIN_D5,
        .pin_d4 = CAM_PIN_D4, .pin_d3 = CAM_PIN_D3, .pin_d2 = CAM_PIN_D2,
        .pin_d1 = CAM_PIN_D1, .pin_d0 = CAM_PIN_D0,
        .pin_vsync = CAM_PIN_VSYNC, .pin_href = CAM_PIN_HREF,
        .pin_pclk = CAM_PIN_PCLK,
        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        .frame_size = FRAMESIZE_QVGA,        // 320x240, matches the Xbox mode
        .jpeg_quality = 12,
        .fb_count = 2,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
    };
    return esp_camera_init(&cfg);
}

void app_main(void) {
    #if defined(CONFIG_FALCON_WIFI_LOG)
    wifi_log_start();
    #endif
    ESP_LOGI(TAG, "Falcon (plain ESP32): OV2640 camera source; no USB device on this chip");

    esp_err_t err = cam_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "camera init failed: %s", esp_err_to_name(err));
        return;
    }

    uint32_t frames = 0, bytes = 0;
    int64_t t0 = esp_timer_get_time();
    for (;;) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) { ESP_LOGW(TAG, "frame grab failed"); vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        frames++; bytes += fb->len;
        esp_camera_fb_return(fb);

        int64_t now = esp_timer_get_time();
        if (now - t0 >= 2000000) {
            ESP_LOGI(TAG, "%lu frames, %lu bytes in %.1fs (%.1f fps, %lu B/frame)",
                     (unsigned long)frames, (unsigned long)bytes, (now - t0) / 1e6,
                     frames * 1e6 / (now - t0),
                     (unsigned long)(frames ? bytes / frames : 0));
            frames = bytes = 0; t0 = now;
        }
    }
}
