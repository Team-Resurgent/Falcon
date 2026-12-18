// Falcon -- live camera source for the OV519 emulation (ESP32-S3 + OV2640).
//
// A task captures RGB565 frames from the camera (esp32-camera), JPEG-encodes each
// one as baseline 4:2:0 (jpge H2V2, standard Huffman tables) and re-orders the
// marker segments into the layout the Xbox Video Chat minidriver insists on:
//     SOI, APP0, DQT x2, DHT x4, SOF0 (at exactly byte 0x24E), SOS, scan data.
// (jpge writes SOF0 BEFORE the DHTs; the segments are independent, so moving them
// is lossless -- same trick as tools/jpeg_h4v1.py encode_xbox420.)
//
// Finished frames go into one of three internal-RAM buffers; the USB packetizer
// (ov519_stream.c) latches the newest at each frame boundary, so the USB side never
// waits on the encoder and never reads a buffer that is being written.
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_camera.h"
#include "img_converters.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "falcon_cam_live.h"

static const char *TAG = "falcon.live";

#define NBUF        3
#define FRAME_MAX   (56 * 1024)     // per-frame buffer (internal RAM)
#define SCRATCH_MAX (160 * 1024)    // raw jpge output before re-ordering (PSRAM)

static uint8_t *s_buf[NBUF];
static uint32_t s_len[NBUF];
static int s_ready = -1;            // newest complete frame
static int s_busy  = -1;            // frame currently being streamed
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static volatile unsigned s_want_w = 320, s_want_h = 240;
static volatile uint32_t s_frames, s_last_len, s_last_ms, s_drops;

// ---- JPEG output sink ------------------------------------------------------
typedef struct { uint8_t *p; size_t cap; size_t n; bool over; } sink_t;

static size_t sink_cb(void *arg, size_t index, const void *data, size_t len) {
    sink_t *s = (sink_t *)arg;
    if (index + len > s->cap) { s->over = true; return len; }
    memcpy(s->p + index, data, len);
    s->n = index + len;
    return len;
}

// Re-order jpge's SOI,APP0,DQT,SOF0,DHT,SOS into SOI,APP0,DQT,DHT,SOF0,SOS.
static bool reorder_for_xbox(const uint8_t *in, size_t n, uint8_t *out, size_t cap, uint32_t *outlen) {
    if (n < 4 || in[0] != 0xFF || in[1] != 0xD8 || n > cap) return false;
    const uint8_t *app0 = NULL, *dqt_first = NULL, *dht_first = NULL, *sof = NULL;
    size_t app0_n = 0, dqt_n = 0, dht_n = 0, sof_n = 0;
    size_t i = 2;
    while (i + 4 <= n) {
        if (in[i] != 0xFF) return false;
        uint8_t mk = in[i + 1];
        size_t ln = ((size_t)in[i + 2] << 8) | in[i + 3];
        if (mk == 0xDA) break;                       // SOS: rest is the scan
        if (i + 2 + ln > n) return false;
        const uint8_t *seg = in + i; size_t seg_n = 2 + ln;
        switch (mk) {
            case 0xE0: if (!app0) app0 = seg; app0_n += seg_n; break;
            case 0xDB: if (!dqt_first) dqt_first = seg; dqt_n += seg_n; break;   // contiguous in jpge output
            case 0xC4: if (!dht_first) dht_first = seg; dht_n += seg_n; break;
            case 0xC0: sof = seg; sof_n = seg_n; break;
            default: return false;
        }
        i += seg_n;
    }
    if (!app0 || !dqt_first || !dht_first || !sof || i + 2 > n) return false;
    size_t o = 0;
    out[o++] = 0xFF; out[o++] = 0xD8;
    memcpy(out + o, app0, app0_n);      o += app0_n;
    memcpy(out + o, dqt_first, dqt_n);  o += dqt_n;
    memcpy(out + o, dht_first, dht_n);  o += dht_n;
    memcpy(out + o, sof, sof_n);        o += sof_n;
    if (o != i) return false;                        // segment sizes must add up
    memcpy(out + o, in + i, n - i);     o += n - i;
    if (o < 0x250 || out[0x24E] != 0xFF || out[0x24F] != 0xC0) return false;
    *outlen = (uint32_t)o;
    return true;
}

// ---- Camera ----------------------------------------------------------------
static framesize_t size_for(unsigned w, unsigned h) {
    if (w <= 160) return FRAMESIZE_QQVGA;      // 160x120
    if (w >= 640) return FRAMESIZE_VGA;        // 640x480
    return FRAMESIZE_QVGA;                      // 320x240
}

static esp_err_t cam_init(framesize_t fs) {
    camera_config_t cfg = {
        .pin_pwdn = -1, .pin_reset = -1,
        .pin_xclk = CONFIG_FALCON_CAM_PIN_XCLK,
        .pin_sccb_sda = CONFIG_FALCON_CAM_PIN_SIOD, .pin_sccb_scl = CONFIG_FALCON_CAM_PIN_SIOC,
        .pin_d0 = CONFIG_FALCON_CAM_PIN_D0, .pin_d1 = CONFIG_FALCON_CAM_PIN_D1,
        .pin_d2 = CONFIG_FALCON_CAM_PIN_D2, .pin_d3 = CONFIG_FALCON_CAM_PIN_D3,
        .pin_d4 = CONFIG_FALCON_CAM_PIN_D4, .pin_d5 = CONFIG_FALCON_CAM_PIN_D5,
        .pin_d6 = CONFIG_FALCON_CAM_PIN_D6, .pin_d7 = CONFIG_FALCON_CAM_PIN_D7,
        .pin_vsync = CONFIG_FALCON_CAM_PIN_VSYNC, .pin_href = CONFIG_FALCON_CAM_PIN_HREF,
        .pin_pclk = CONFIG_FALCON_CAM_PIN_PCLK,
        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0, .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_RGB565,
        .frame_size = fs,                      // the driver sizes its DMA buffers at init, so
                                               // a size change needs a full deinit/init
        .jpeg_quality = 12,
        .fb_count = 2,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
    };
    return esp_camera_init(&cfg);
}

static bool cam_start(unsigned w, unsigned h) {
    esp_err_t err = cam_init(size_for(w, h));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "camera init failed: %s (check the pin map / ribbon cable)", esp_err_to_name(err));
        return false;
    }
    sensor_t *sen = esp_camera_sensor_get();
    ESP_LOGI(TAG, "camera up at %ux%u: sensor PID 0x%04x", w, h, sen ? sen->id.PID : 0);
    if (sen) {
#ifdef CONFIG_FALCON_CAM_VFLIP
        sen->set_vflip(sen, 1);
#endif
#ifdef CONFIG_FALCON_CAM_HMIRROR
        sen->set_hmirror(sen, 1);
#endif
    }
    return true;
}

// No (more) live video: drop the cached frame so the stream falls back to the
// built-in test card instead of freezing on the last picture.
static void live_clear(void) {
    portENTER_CRITICAL(&s_lock);
    s_ready = -1;
    portEXIT_CRITICAL(&s_lock);
}

static void live_task(void *arg) {
    (void)arg;
    int grab_fails = 0;
    unsigned cur_w = s_want_w, cur_h = s_want_h;
    if (!cam_start(cur_w, cur_h)) { ESP_LOGW(TAG, "no camera: serving the test card"); live_clear(); vTaskDelete(NULL); return; }

    uint8_t *scratch = heap_caps_malloc(SCRATCH_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!scratch) { ESP_LOGE(TAG, "no PSRAM for the encoder scratch buffer (is PSRAM enabled?)"); vTaskDelete(NULL); return; }
    const size_t scratch_cap = SCRATCH_MAX;

    int quality = CONFIG_FALCON_CAM_JPEG_QUALITY;

    for (;;) {
        if (s_want_w != cur_w || s_want_h != cur_h) {
            cur_w = s_want_w; cur_h = s_want_h;
            ESP_LOGI(TAG, "output size -> %ux%u (re-initialising the camera)", cur_w, cur_h);
            esp_camera_deinit();
            if (!cam_start(cur_w, cur_h)) { ESP_LOGW(TAG, "camera lost: serving the test card"); live_clear(); vTaskDelete(NULL); return; }
            continue;
        }
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            if (++grab_fails == 20) { ESP_LOGW(TAG, "camera stalled: serving the test card until it recovers"); live_clear(); }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        grab_fails = 0;

        int64_t t0 = esp_timer_get_time();
        sink_t sk = { .p = scratch, .cap = scratch_cap, .n = 0, .over = false };
        bool ok = fmt2jpg_cb(fb->buf, fb->len, fb->width, fb->height, fb->format,
                             (uint8_t)quality, sink_cb, &sk) && !sk.over;
        esp_camera_fb_return(fb);

        int idx = -1;
        if (ok) {
            portENTER_CRITICAL(&s_lock);
            for (int k = 0; k < NBUF; k++) if (k != s_ready && k != s_busy) { idx = k; break; }
            portEXIT_CRITICAL(&s_lock);
        }
        uint32_t out_len = 0;
        if (ok && idx >= 0 && reorder_for_xbox(scratch, sk.n, s_buf[idx], FRAME_MAX, &out_len)) {
            s_len[idx] = out_len;
            portENTER_CRITICAL(&s_lock);
            s_ready = idx;
            portEXIT_CRITICAL(&s_lock);
            s_frames++; s_last_len = out_len;
            if (out_len > FRAME_MAX - 4096 && quality > 20) quality -= 6;       // getting tight
            else if (out_len < FRAME_MAX / 3 && quality < CONFIG_FALCON_CAM_JPEG_QUALITY) quality += 2;
        } else {
            s_drops++;
            if (ok && idx >= 0 && sk.n > FRAME_MAX && quality > 20) quality -= 8;   // too big: shrink
            else if (s_drops < 5) ESP_LOGW(TAG, "frame dropped (ok=%d idx=%d n=%u)", ok, idx, (unsigned)sk.n);
        }
        s_last_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        vTaskDelay(1);   // let lower-priority work run even if the camera outpaces us
    }
}

// ---- Public API ------------------------------------------------------------
void falcon_live_start(void) {
    for (int i = 0; i < NBUF; i++) {
        s_buf[i] = heap_caps_malloc(FRAME_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_buf[i]) s_buf[i] = heap_caps_malloc(FRAME_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_buf[i]) { ESP_LOGE(TAG, "frame buffer %d alloc failed", i); return; }
    }
    // Core 1: the USB device controller and TinyUSB run on core 0, and the camera ISR
    // is allocated on the core that calls esp_camera_init() (this task).
    xTaskCreatePinnedToCore(live_task, "falcon_live", 16 * 1024, NULL, 3, NULL, 1);
}

void falcon_live_set_size(unsigned w, unsigned h) { s_want_w = w; s_want_h = h; }

bool falcon_live_acquire(const uint8_t **data, uint32_t *len) {
    bool ok = false;
    portENTER_CRITICAL_SAFE(&s_lock);
    if (s_ready >= 0) {
        s_busy = s_ready;
        *data = s_buf[s_busy];
        *len = s_len[s_busy];
        ok = true;
    }
    portEXIT_CRITICAL_SAFE(&s_lock);
    return ok;
}

void falcon_live_release(void) {
    portENTER_CRITICAL_SAFE(&s_lock);
    s_busy = -1;
    portEXIT_CRITICAL_SAFE(&s_lock);
}

void falcon_live_stats(uint32_t *frames, uint32_t *last_len, uint32_t *last_ms, uint32_t *drops) {
    *frames = s_frames; *last_len = s_last_len; *last_ms = s_last_ms; *drops = s_drops;
}
