/*
 * 视频录制模块 — MJPEG-AVI 容器
 * 双击开始录制，录制中双击停止（存储写满自动停）。
 * 每帧：esp_camera 采集 RGB565 -> frame2jpg 软件编码(quality 90) -> 追加写 SPIFFS。
 * 优化：帧先全部缓存在 PSRAM 大缓冲，录制结束后一次性落盘 —— 录制期间无写盘
 * 阻塞，帧率取决于采集+编码速度；AVI 头按实测 fps 回填，电脑播放速度与真实一致。
 * 录制期间周期刷屏幕取景画面（VGA 中心 1/2 降采样）。
 */
#include "bothub.h"
#include "board_config.h"

#include <esp_log.h>
#include <esp_camera.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <img_converters.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <unistd.h>

static const char* TAG = "video";

#pragma pack(push, 1)
struct AviHeaderBlock {
    char riff[4];            /* "RIFF" */
    uint32_t riff_size;      /* 回填: 文件总长 - 8 */
    char avi_[4];            /* "AVI " */
    char list_hdrl[4];       /* "LIST" */
    uint32_t hdrl_size;      /* 4 + (8+56) + (8+40) */
    char hdrl[4];            /* "hdrl" */
    char avih[4];            /* "avih" */
    uint32_t avih_size;      /* 56 */
    uint32_t usec_per_frame; /* 回填 */
    uint32_t max_bytes_per_sec;
    uint32_t granularity;
    uint32_t flags;          /* 0x10 AVIF_HASINDEX */
    uint32_t total_frames;   /* 回填 */
    uint32_t init_frames;
    uint32_t streams;
    uint32_t suggest_buffer_size;
    uint32_t width;
    uint32_t height;
    uint32_t reserved[4];
    char strh[4];            /* "strh" */
    uint32_t strh_size;      /* 56 */
    char fcc_type[4];        /* "vids" */
    char fcc_handler[4];     /* "MJPG" */
    uint32_t sflags;
    uint32_t priority;
    uint32_t initial_frames;
    uint32_t scale;          /* 1 */
    uint32_t rate;           /* 回填 fps */
    uint32_t start;
    uint32_t length;         /* 回填帧数 */
    uint32_t suggested_buffer_size;
    uint32_t quality;        /* 0xFFFFFFFF */
    uint32_t sample_size;
    uint16_t rc_left, rc_top, rc_right, rc_bottom;
    char strf[4];            /* "strf" */
    uint32_t strf_size;      /* 40 */
    uint32_t bi_size;        /* 40 */
    uint32_t bi_width;
    uint32_t bi_height;
    uint16_t bi_planes;      /* 1 */
    uint16_t bi_bit_count;   /* 24 */
    char bi_compression[4];  /* "MJPG" */
    uint32_t bi_image_size;  /* w*h*3 */
    uint32_t bi_xppm, bi_yppm;
    uint32_t bi_clr_used, bi_clr_important;
};
struct MovListBlock {
    char list[4];        /* "LIST" */
    uint32_t list_size;  /* 回填: 4 + movi 数据长 */
    char movi[4];        /* "movi" */
};
#pragma pack(pop)

#define MAX_FRAMES 200       /* PSRAM/flash 双重上限 */
#define FRAME_POOL_BYTES 6200000u  /* 帧池上限；PSRAM 总 8MB，扣 camera fb/display fb/vf 后安全值 */

struct FrameIndex { uint32_t offset; uint32_t size; };
static FrameIndex s_index[MAX_FRAMES];
static uint8_t* s_frame_pool = nullptr;  /* PSRAM 帧数据池 */

static bool s_recording = false;
static volatile bool s_stop_req = false;
static int s_video_count = 0;

bool video_is_recording(void) { return s_recording; }
void video_request_stop(void) { s_stop_req = true; }
int video_count(void) { return s_video_count; }

static void video_record_impl(void) {
    if (app_is_busy()) { app_set_message("忙..."); return; }
    app_set_busy(true);
    app_set_mode(MODE_RECORDING);
    s_recording = true;
    s_stop_req = false;

    char path[64];
    snprintf(path, sizeof(path), "/storage/video_%03d.avi", s_video_count);
    FILE* f = fopen(path, "wb");
    if (!f) {
        app_set_message("无法建立文件");
        s_recording = false;
        app_set_busy(false);
        app_set_mode(MODE_IDLE);
        return;
    }

    AviHeaderBlock hdr = {};
    memcpy(hdr.riff, "RIFF", 4); memcpy(hdr.avi_, "AVI ", 4);
    memcpy(hdr.list_hdrl, "LIST", 4); memcpy(hdr.hdrl, "hdrl", 4);
    memcpy(hdr.avih, "avih", 4);
    hdr.hdrl_size = 4 + (8 + 56) + (8 + 40);
    hdr.avih_size = 56;
    hdr.usec_per_frame = 100000;
    hdr.flags = 0x10;
    hdr.streams = 1;
    hdr.width = VIDEO_W;
    hdr.height = VIDEO_H;
    hdr.suggest_buffer_size = VIDEO_W * VIDEO_H * 3;
    memcpy(hdr.strh, "strh", 4);
    hdr.strh_size = 56;
    memcpy(hdr.fcc_type, "vids", 4);
    memcpy(hdr.fcc_handler, "MJPG", 4);
    hdr.scale = 1;
    hdr.rate = 10;
    hdr.suggested_buffer_size = VIDEO_W * VIDEO_H * 3;
    hdr.quality = 0xFFFFFFFF;
    hdr.rc_right = VIDEO_W;
    hdr.rc_bottom = VIDEO_H;
    memcpy(hdr.strf, "strf", 4);
    hdr.strf_size = 40;
    hdr.bi_size = 40;
    hdr.bi_width = VIDEO_W;
    hdr.bi_height = VIDEO_H;
    hdr.bi_planes = 1;
    hdr.bi_bit_count = 24;
    memcpy(hdr.bi_compression, "MJPG", 4);
    hdr.bi_image_size = VIDEO_W * VIDEO_H * 3;

    MovListBlock movi = {};
    memcpy(movi.list, "LIST", 4);
    memcpy(movi.movi, "movi", 4);

    fwrite(&hdr, 1, sizeof(hdr), f);
    fwrite(&movi, 1, sizeof(movi), f);

    uint16_t* vf = (uint16_t*)heap_caps_malloc(
        (size_t)DISPLAY_WIDTH * DISPLAY_HEIGHT * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_frame_pool = (uint8_t*)heap_caps_malloc(
        FRAME_POOL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_frame_pool) {
        if (vf) heap_caps_free(vf);
        fclose(f);
        remove(path);
        app_set_message("内存不足");
        s_recording = false;
        app_set_busy(false);
        app_set_mode(MODE_IDLE);
        return;
    }
    uint32_t pool_used = 0;

    app_set_message("录像中 双击停");

    int frames = 0;
    int64_t t_start = esp_timer_get_time();
    uint32_t movi_bytes = 0;
    int64_t cap_us = 0, enc_us = 0;  /* 采集/编码耗时分解 */

    while (!s_stop_req && frames < MAX_FRAMES) {
        int64_t tc0 = esp_timer_get_time();
        camera_fb_t* fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGE(TAG, "fb_get failed, free PSRAM=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            vTaskDelay(1);
            continue;
        }
        int64_t tc1 = esp_timer_get_time();
        cap_us += tc1 - tc0;

        uint8_t* jpg = nullptr;
        size_t jpg_len = 0;
        if (fb->format == PIXFORMAT_JPEG) {
            jpg = (uint8_t*)malloc(fb->len);
            if (jpg) { memcpy(jpg, fb->buf, fb->len); jpg_len = fb->len; }
        } else {
            frame2jpg(fb, 90, &jpg, &jpg_len);
        }
        enc_us += esp_timer_get_time() - tc1;
        /* 注：采集/编码串行实测 33ms/289ms。真正的并行需要 fb_count=2 +
         * 双线程，收益上限 ~3.4fps，复杂度高暂不做。 */

        /* 取景：仅刷屏帧做 VGA 中心 1/2 采样（避免每帧浪费 CPU） */
        bool want_vf = vf && (frames % 15) == 0 && fb->format == PIXFORMAT_RGB565 &&
                       fb->width == VIDEO_W && fb->height == VIDEO_H;
        if (want_vf) {
            const uint16_t* src = (const uint16_t*)fb->buf;
            int x0 = (VIDEO_W - DISPLAY_WIDTH * 2) / 2;
            int y0 = (VIDEO_H - DISPLAY_HEIGHT * 2) / 2;
            for (int y = 0; y < DISPLAY_HEIGHT; y++) {
                const uint16_t* sr = src + (size_t)(y0 + y * 2) * VIDEO_W + x0;
                uint16_t* dst = vf + (size_t)y * DISPLAY_WIDTH;
                for (int x = 0; x < DISPLAY_WIDTH; x++) dst[x] = sr[x * 2];
            }
        }

        esp_camera_fb_return(fb);
        if (!jpg || jpg_len == 0) { free(jpg); continue; }
        if (pool_used + 8 + jpg_len + 1 > FRAME_POOL_BYTES) {
            free(jpg);
            ESP_LOGW(TAG, "frame pool full at %d frames", frames);
            break;
        }

        uint8_t* dst = s_frame_pool + pool_used;
        memcpy(dst, "00dc", 4);
        uint32_t len32 = (uint32_t)jpg_len;
        memcpy(dst + 4, &len32, 4);
        memcpy(dst + 8, jpg, jpg_len);
        if (jpg_len & 1) dst[8 + jpg_len] = 0;

        s_index[frames].offset = movi_bytes + 4;
        s_index[frames].size = (uint32_t)jpg_len;
        movi_bytes += 8 + (uint32_t)jpg_len + (jpg_len & 1);
        pool_used += 8 + (uint32_t)jpg_len + (jpg_len & 1);
        frames++;
        free(jpg);

        if (want_vf) {
            display_show_viewfinder(vf, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        }

        if (frames % 60 == 0) {
            char msg[96];
            snprintf(msg, sizeof(msg), "录像 %d帧 %luKB", frames,
                     (unsigned long)(movi_bytes / 1024));
            app_set_message(msg);
        }

        if (pool_used > FRAME_POOL_BYTES - 100000u) break;
    }
    int64_t dur_us = esp_timer_get_time() - t_start;
    int real_fps = dur_us > 0 ? (int)((int64_t)frames * 1000000 / dur_us) : 0;
    if (real_fps < 1) real_fps = 1;

    if (vf) { heap_caps_free(vf); vf = nullptr; }

    if (frames == 0) {
        heap_caps_free(s_frame_pool); s_frame_pool = nullptr;
        fclose(f);
        remove(path);
        app_set_message("录像为空");
        s_recording = false;
        s_stop_req = false;
        app_set_busy(false);
        app_set_mode(MODE_IDLE);
        return;
    }

    /* 录制结束：分块落盘（大块 fwrite 到 SPIFFS 不可靠，实测会中途损坏/短写） */
    app_set_message("保存中...");
    {
        const uint32_t CHUNK = 65536;
        uint32_t written = 0;
        while (written < pool_used) {
            uint32_t n = pool_used - written > CHUNK ? CHUNK : pool_used - written;
            size_t got = fwrite(s_frame_pool + written, 1, n, f);
            if (got != n) {
                ESP_LOGE(TAG, "write fail at %u/%u (got=%u)", written, pool_used, (unsigned)got);
                break;
            }
            written += n;
        }
        if (written != pool_used) {
            ESP_LOGE(TAG, "short write: %u/%u", written, pool_used);
        }
        fflush(f);
    }
    heap_caps_free(s_frame_pool);
    s_frame_pool = nullptr;

    fwrite("idx1", 4, 1, f);
    for (int i = 0; i < frames; i++) {
        fwrite("00dc", 4, 1, f);
        uint32_t fl = 0x10;
        fwrite(&fl, 4, 1, f);
        fwrite(&s_index[i].offset, 4, 1, f);
        fwrite(&s_index[i].size, 4, 1, f);
    }
    fflush(f);

    uint32_t idx1_size = (uint32_t)frames * 16;
    movi.list_size = 4 + pool_used;
    uint32_t file_total = (uint32_t)(ftell(f)) + 8 + idx1_size;  /* 以文件实际位置为准 */
    hdr.riff_size = file_total - 8;
    hdr.usec_per_frame = (uint32_t)(1000000u / (uint32_t)real_fps);
    hdr.total_frames = (uint32_t)frames;
    hdr.rate = (uint32_t)real_fps;
    hdr.length = (uint32_t)frames;
    hdr.max_bytes_per_sec = (uint32_t)(movi_bytes / (dur_us / 1000000 + 1));

    fseek(f, 0, SEEK_SET);
    fwrite(&hdr, 1, sizeof(hdr), f);
    fwrite(&movi, 1, sizeof(movi), f);
    fflush(f);

    /* 回读校验头部关键回填字段（fps/帧数），失败则重试一次 */
    {
        AviHeaderBlock check = {};
        fseek(f, 0, SEEK_SET);
        size_t got = fread(&check, 1, sizeof(check), f);
        if (got != sizeof(check) || check.usec_per_frame != hdr.usec_per_frame ||
            check.total_frames != hdr.total_frames) {
            ESP_LOGE(TAG, "header verify failed, retry");
            fseek(f, 0, SEEK_SET);
            fwrite(&hdr, 1, sizeof(hdr), f);
            fwrite(&movi, 1, sizeof(movi), f);
            fflush(f);
        }
    }
    fsync(fileno(f));
    fclose(f);

    s_video_count++;
    char msg[96];
    int fps10 = (int)((int64_t)frames * 10000000 / dur_us);  /* fps*10 */
    snprintf(msg, sizeof(msg), "已存 video_%03d.avi %d帧 %d.%dfps %luKB",
             s_video_count - 1, frames, fps10 / 10, fps10 % 10,
             (unsigned long)((movi_bytes + 1023) / 1024));
    app_set_message(msg);
    ESP_LOGI(TAG, "video saved: frames=%d fps=%d bytes=%lu dur=%lldms "
             "avg: capture=%lldms encode=%lldms",
             frames, real_fps, (unsigned long)movi_bytes, (long long)(dur_us / 1000),
             (long long)(frames ? cap_us / frames / 1000 : 0),
             (long long)(frames ? enc_us / frames / 1000 : 0));

    s_recording = false;
    s_stop_req = false;
    app_set_busy(false);
    app_set_mode(MODE_IDLE);
}

void video_task_entry(void) {
    BaseType_t ok = xTaskCreate([](void*) {
        video_record_impl();
        vTaskDelete(nullptr);
    }, "video", 16384, nullptr, 3, nullptr);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "video task create FAILED (stack 16KB, free internal=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        app_set_message("任务创建失败");
    } else {
        ESP_LOGI(TAG, "video task started");
    }
}
