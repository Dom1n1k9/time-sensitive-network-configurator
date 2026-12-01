/* I2S speaker (MAX98357A) for esp32-01 — LEGACY I2S TX.
 *
 * Audio out = fetch the WHOLE TTS WAV over HTTP from the brain, buffer it, then
 * play from RAM via I2S (smooth — no network-streaming jitter). A worker task
 * keeps the DMA fed (PCM during a clip, silence otherwise = no buzz).
 *
 * Pins: BCLK=23  WS/LRC=4  DIN=5.  22050 Hz, 16-bit mono.
 */
#include "htsn_audio.h"

#include "esp_log.h"
#include "driver/i2s.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include <string.h>
#include <stdlib.h>
#include <math.h>

static const char *TAG = "audio";

#define AUDIO_BCLK_GPIO 23
#define AUDIO_WS_GPIO   4
#define AUDIO_DIN_GPIO  5
#define AUDIO_PORT      I2S_NUM_0
#define AUDIO_RATE      8000
#define AUDIO_URL_MAX   256
#define AUDIO_DL_MAX    (300 * 1024)

typedef struct { int kind; int freq; int ms; char url[AUDIO_URL_MAX]; } audio_msg;

static bool s_ready = false;
static volatile bool s_playing = false;
static QueueHandle_t s_q = NULL;

bool htsn_audio_ready(void) { return s_ready; }
bool htsn_audio_busy(void) { return s_playing; }
void htsn_audio_stream_b64(const char *b64) { (void)b64; }   /* unused (URL playback) */

static void i2s_write_n(const void *d, size_t len)
{
    const uint8_t *p = d;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 2048) chunk = 2048;
        size_t w = 0;
        if (i2s_write(AUDIO_PORT, p + off, chunk, &w, pdMS_TO_TICKS(2000)) != ESP_OK) break;
        if (w == 0) break;
        off += w;
    }
}

static void play_tone(int hz, int ms)
{
    if (hz <= 0 || ms <= 0) return;
    int total = AUDIO_RATE * ms / 1000;
    int16_t b[512];
    int n = 0;
    for (int i = 0; i < total; i++) {
        b[n++] = (int16_t)(11000.0f * sinf(2.0f * (float)M_PI * (float)hz * (float)i / (float)AUDIO_RATE));
        if (n == 512) { i2s_write_n(b, sizeof(b)); n = 0; }
    }
    if (n) i2s_write_n(b, (size_t)n * 2);
    ESP_LOGI(TAG, "tone %d Hz %d ms", hz, ms);
}

static uint8_t *http_fetch(const char *url, size_t *out_len)
{
    *out_len = 0;
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 8000 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return NULL;
    if (esp_http_client_open(c, 0) != ESP_OK) { ESP_LOGW(TAG, "open fail"); esp_http_client_cleanup(c); return NULL; }
    int clen = esp_http_client_fetch_headers(c);
    if (clen <= 0 || clen > AUDIO_DL_MAX) { ESP_LOGW(TAG, "bad len %d", clen); esp_http_client_close(c); esp_http_client_cleanup(c); return NULL; }
    uint8_t *buf = malloc((size_t)clen + 16);
    if (!buf) { ESP_LOGW(TAG, "oom %d", clen); esp_http_client_close(c); esp_http_client_cleanup(c); return NULL; }
    int total = 0;
    while (total < clen) {
        int r = esp_http_client_read(c, (char *)buf + total, clen - total);
        if (r <= 0) break;
        total += r;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    *out_len = (size_t)total;
    return buf;
}

static void play_wav(const uint8_t *b, size_t n)
{
    if (n < 44 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) { ESP_LOGW(TAG, "not WAV"); return; }
    size_t off = 12;
    while (off + 8 <= n) {
        uint32_t sz = (uint32_t)b[off+4] | ((uint32_t)b[off+5] << 8) |
                      ((uint32_t)b[off+6] << 16) | ((uint32_t)b[off+7] << 24);
        if (!memcmp(b + off, "data", 4)) {
            size_t start = off + 8;
            size_t avail = (start <= n) ? (n - start) : 0;
            size_t dlen = (sz < avail) ? sz : avail;
            ESP_LOGI(TAG, "play WAV %u bytes", (unsigned)dlen);
            i2s_write_n(b + start, dlen);
            return;
        }
        off += 8 + sz + (sz & 1);
    }
    ESP_LOGW(TAG, "no data chunk");
}

static void audio_task(void *arg)
{
    (void)arg;
    audio_msg m;
    static const int16_t zeros[1024] = {0};
    for (;;) {
        if (xQueueReceive(s_q, &m, 0) == pdTRUE) {
            s_playing = true;
            if (m.kind == 0) {
                play_tone(m.freq, m.ms);
            } else {
                size_t len = 0;
                uint8_t *buf = http_fetch(m.url, &len);
                if (buf && len) play_wav(buf, len);
                free(buf);
            }
            s_playing = false;
        } else {
            size_t w = 0;
            i2s_write(AUDIO_PORT, zeros, sizeof(zeros), &w, pdMS_TO_TICKS(500));
        }
    }
}

void htsn_audio_tone(int hz, int ms)
{
    if (!s_ready) return;
    audio_msg m = { .kind = 0, .freq = hz, .ms = ms };
    xQueueSend(s_q, &m, 0);
}

void htsn_audio_play_url(const char *url)
{
    if (!s_ready || !url || !url[0]) return;
    audio_msg m = { .kind = 1 };
    strncpy(m.url, url, sizeof(m.url) - 1);
    xQueueSend(s_q, &m, 0);
}

void htsn_audio_init(void)
{
    if (s_ready) return;
    i2s_config_t cfg = {
        .mode = I2S_MODE_MASTER | I2S_MODE_TX,
        .sample_rate = AUDIO_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
        .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 6,
        .dma_buf_len = 256,
        .use_apll = false,
        .tx_desc_auto_clear = true,
        .fixed_mclk = 0,
    };
    if (i2s_driver_install(AUDIO_PORT, &cfg, 0, NULL) != ESP_OK) { ESP_LOGW(TAG, "install fail"); return; }
    i2s_pin_config_t pins = {
        .mck_io_num = I2S_PIN_NO_CHANGE, .bck_io_num = AUDIO_BCLK_GPIO,
        .ws_io_num = AUDIO_WS_GPIO, .data_out_num = AUDIO_DIN_GPIO, .data_in_num = I2S_PIN_NO_CHANGE,
    };
    if (i2s_set_pin(AUDIO_PORT, &pins) != ESP_OK) { ESP_LOGW(TAG, "set_pin fail"); return; }
    s_q = xQueueCreate(4, sizeof(audio_msg));
    xTaskCreate(audio_task, "htsn_audio", 6144, NULL, 4, NULL);
    s_ready = true;
    ESP_LOGI(TAG, "MAX98357A legacy ready (BCLK23 WS4 DIN5 %d) full-WAV", AUDIO_RATE);
}
