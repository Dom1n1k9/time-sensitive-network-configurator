/* INMP441 I2S mic capture (esp32-01) — see htsn_mic.h. */
#include "htsn_mic.h"

#include "esp_log.h"
#include "driver/i2s_std.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include <string.h>
#include <stdlib.h>

static const char *TAG = "mic";

#define MIC_BCLK_GPIO  GPIO_NUM_14
#define MIC_WS_GPIO    GPIO_NUM_15
#define MIC_SD_GPIO    GPIO_NUM_13
#define MIC_RATE       16000
#define MIC_MAX_MS     8000
#ifndef STT_URL
#define STT_URL        "http://192.168.0.183:8080/stt"
#endif

static i2s_chan_handle_t s_rx = NULL;
static bool s_ready = false;
static QueueHandle_t s_q = NULL;

bool htsn_mic_ready(void) { return s_ready; }

static void put32(uint8_t *p, uint32_t v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void put16(uint8_t *p, uint16_t v) { p[0]=v; p[1]=v>>8; }

static void wav_header(uint8_t *h, uint32_t data_len, uint32_t rate)
{
    memcpy(h, "RIFF", 4); put32(h+4, 36 + data_len); memcpy(h+8, "WAVE", 4);
    memcpy(h+12, "fmt ", 4); put32(h+16, 16); put16(h+20, 1); put16(h+22, 1);
    put32(h+24, rate); put32(h+28, rate * 2); put16(h+32, 2); put16(h+34, 16);
    memcpy(h+36, "data", 4); put32(h+40, data_len);
}

static void http_post(const char *url, const uint8_t *data, int len)
{
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 15000 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return;
    esp_http_client_set_method(c, HTTP_METHOD_POST);
    esp_http_client_set_header(c, "Content-Type", "audio/wav");
    if (esp_http_client_open(c, len) == ESP_OK) {
        esp_http_client_write(c, (const char *)data, len);
        esp_http_client_fetch_headers(c);
        char rbuf[64];
        esp_http_client_read(c, rbuf, sizeof(rbuf) - 1);
        esp_http_client_close(c);
    }
    esp_http_client_cleanup(c);
}

static void mic_task(void *arg)
{
    (void)arg;
    int ms;
    for (;;) {
        if (xQueueReceive(s_q, &ms, portMAX_DELAY) != pdTRUE) continue;
        int total = MIC_RATE * ms / 1000;
        if (total <= 0) continue;
        uint8_t *wav = malloc(44 + (size_t)total * 2);
        if (!wav) continue;
        wav_header(wav, (uint32_t)total * 2, MIC_RATE);
        int16_t *out = (int16_t *)(wav + 44);
        int got = 0;
        int32_t buf[512];
        while (got < total) {
            size_t rd = 0;
            if (i2s_channel_read(s_rx, buf, sizeof(buf), &rd, pdMS_TO_TICKS(1000)) != ESP_OK) break;
            int frames = (int)(rd / (2 * sizeof(int32_t)));
            if (frames > total - got) frames = total - got;
            for (int i = 0; i < frames; i++) {
                int32_t l = buf[2 * i], r = buf[2 * i + 1];
                int32_t sv = (labs(l) > labs(r)) ? l : r;   /* pick active channel */
                out[got + i] = (int16_t)(sv >> 16);          /* 24-bit MSB -> 16-bit */
            }
            got += frames;
            if (frames == 0) break;
        }
        ESP_LOGI(TAG, "captured %d ms -> POST %s", ms, STT_URL);
        http_post(STT_URL, wav, 44 + got * 2);
        free(wav);
    }
}

void htsn_mic_init(void)
{
    if (s_ready) return;
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    if (i2s_new_channel(&chan, NULL, &s_rx) != ESP_OK) { ESP_LOGW(TAG, "rx new_channel failed"); return; }
    i2s_std_config_t std = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(MIC_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, .bclk = MIC_BCLK_GPIO, .ws = MIC_WS_GPIO,
            .dout = I2S_GPIO_UNUSED, .din = MIC_SD_GPIO, .invert_flags = { 0 },
        },
    };
    if (i2s_channel_init_std_mode(s_rx, &std) != ESP_OK) {
        ESP_LOGW(TAG, "rx init std failed"); i2s_del_channel(s_rx); s_rx = NULL; return;
    }
    i2s_channel_enable(s_rx);
    s_q = xQueueCreate(2, sizeof(int));
    xTaskCreate(mic_task, "htsn_mic", 6144, NULL, 3, NULL);
    s_ready = true;
    ESP_LOGI(TAG, "INMP441 ready (BCLK=14 WS=15 SD=13, %d Hz)", MIC_RATE);
}

void htsn_mic_listen(int ms)
{
    if (!s_ready) return;
    if (ms < 200) ms = 200;
    if (ms > MIC_MAX_MS) ms = MIC_MAX_MS;
    xQueueSend(s_q, &ms, 0);
}
