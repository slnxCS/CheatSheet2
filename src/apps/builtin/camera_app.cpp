#include "fonts/fonts.h"
#include "apps/builtin/camera_app.h"
#include "drivers/camera_driver.h"
#include "drivers/jpeg_decoder.h"
#include "drivers/input.h"
#include "services/lang_service.h"
#include "services/ai_link.h"
#include "services/time_service.h"
#include "services/storage_service.h"
#include "ui/theme.h"
#include <Arduino.h>
#include <algorithm>
#include <atomic>
#include <esp_timer.h>
#include <FS.h>
#include <LittleFS.h>
#include <SD_MMC.h>

#define SCREEN_W 320
#define SCREEN_H 240
#define IMG_W SCREEN_W
#define IMG_H SCREEN_H        // превью во весь экран; шапка/подсказки — поверх
#define PREVIEW_W 400          // 1/4 UXGA
#define PREVIEW_H 300

// --- State ---
static lv_obj_t* parent_ref = nullptr;
static lv_obj_t* lbl_status = nullptr;
static lv_obj_t* canvas = nullptr;
static lv_timer_t* refresh_timer = nullptr;

static uint8_t* canvas_buf = nullptr;
static uint8_t* temp_buf = nullptr;
static uint32_t canvas_stride = 0;

// --- Плашка «Снято» ---
static lv_obj_t* toast = nullptr;
static lv_obj_t* toast_lbl = nullptr;

static void toast_set(const char* text, lv_color_t bg) {
    if (!parent_ref) return;

    if (!toast) {
        toast = lv_obj_create(parent_ref);
        lv_obj_set_size(toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_radius(toast, 12, 0);
        lv_obj_set_style_border_width(toast, 0, 0);
        lv_obj_set_style_pad_all(toast, 14, 0);
        lv_obj_set_style_bg_opa(toast, LV_OPA_90, 0);
        lv_obj_set_scrollbar_mode(toast, LV_SCROLLBAR_MODE_OFF);
        lv_obj_remove_flag(toast, LV_OBJ_FLAG_SCROLLABLE);

        toast_lbl = lv_label_create(toast);
        lv_obj_set_style_text_color(toast_lbl, lv_color_white(), 0);
        lv_obj_set_style_text_font(toast_lbl, &lv_font_cyr_24, 0);
        lv_obj_set_style_text_align(toast_lbl, LV_TEXT_ALIGN_CENTER, 0);
    }

    lv_obj_set_style_bg_color(toast, bg, 0);
    lv_label_set_text(toast_lbl, text);
    lv_obj_center(toast);
}

static void toast_hide() {
    if (toast) {
        lv_obj_delete(toast);
        toast = nullptr;
        toast_lbl = nullptr;
    }
}

static bool preview_active = false;
static bool saving = false;
static bool vf_mode = false;   // видоискатель для чата «ИИ» (см. camera_viewfinder_*)

static int cam_brightness = 0;
static std::atomic<int> cam_focus{512};
static std::atomic<int> focus_delta{0};
static std::atomic<bool> preview_fill{false};
static std::atomic<bool> cap_task_alive{false};
static std::atomic<bool> focusing{false};
static std::atomic<bool> focus_adjusted{false};
static bool shown_focusing = false;
static int64_t focus_settled_us = 0;

// Оба воркера работают с фокусом по очереди. Съёмка ждёт освобождения кадра превью.
struct FocusScan {
    int next = -1;
    int best = 512;
    int fine_center = 512;
    uint32_t best_score = 0;
    uint32_t reference = 0;
    uint32_t retry_at = 0;
    uint8_t changed_frames = 0;
    bool manual = false;
    bool available = false;
};

static FocusScan af;

enum class PreviewFrame { Idle, Requested, Ready, Failed };
static std::atomic<PreviewFrame> preview_frame{PreviewFrame::Idle};
static constexpr uint32_t PREVIEW_REQUEST = 1;
static constexpr uint32_t PREVIEW_STOP = 2;
static TaskHandle_t pv_task = nullptr;
static std::atomic<bool> pv_stopped{true};
static uint8_t* work_buf = nullptr;
static lv_timer_t* toast_timer = nullptr;
static lv_timer_t* open_timer = nullptr;

// Кадр уже транспонирован декодером. Вписываем его или обрезаем по центру.
static void scale_image(const uint16_t* src, int src_w, int src_h, int src_stride,
                        uint16_t* dst, int dst_w, int dst_h, uint32_t dst_stride) {
    const bool fill = preview_fill.load();
    if (!fill) memset(dst, 0, (size_t)dst_stride * dst_h);

    const int scale_w = (dst_w << 16) / src_w;
    const int scale_h = (dst_h << 16) / src_h;
    const int scale = fill ? std::max(scale_w, scale_h) : std::min(scale_w, scale_h);
    const int round = fill ? 65535 : 0;
    const int out_w = std::max(1, (src_w * scale + round) >> 16);
    const int out_h = std::max(1, (src_h * scale + round) >> 16);
    const int x0 = (dst_w - out_w) / 2;
    const int y0 = (dst_h - out_h) / 2;
    const int left = std::max(x0, 0);
    const int top = std::max(y0, 0);
    const int right = std::min(x0 + out_w, dst_w);
    const int bottom = std::min(y0 + out_h, dst_h);
    const int x_step = (src_w << 16) / out_w;
    const int y_step = (src_h << 16) / out_h;

    for (int y = top; y < bottom; y++) {
        auto* row = (uint16_t*)((uint8_t*)dst + y * dst_stride);
        const uint16_t* src_row = src + (((y - y0) * y_step) >> 16) * src_stride;
        int src_x = (left - x0) * x_step;
        for (int x = left; x < right; x++, src_x += x_step) {
            row[x] = src_row[src_x >> 16];
        }
    }
}

static bool set_focus(int pos) {
    const int previous = cam_focus;
    if (!camera_set_focus(pos)) return false;
    cam_focus = pos;
    if (pos != previous) focus_settled_us = esp_timer_get_time() + 20000;
    return true;
}

static inline int af_luma(uint16_t pixel) {
    return (((pixel >> 11) & 31) * 3 + ((pixel >> 5) & 63) * 3 + (pixel & 31)) >> 2;
}

static uint32_t text_edge_score(const uint16_t* pixels, int w, int h) {
    uint32_t score = 0;
    // Границы букв ищем по обеим осям в центральной части кадра.
    for (int y = h / 4 + 2; y < h * 3 / 4; y += 2) {
        const uint16_t* row = pixels + y * PREVIEW_H;
        for (int x = w / 4 + 2; x < w * 3 / 4; x += 2) {
            const int center = af_luma(row[x]);
            const int horizontal = center - af_luma(row[x - 2]);
            const int vertical = center - af_luma(row[x - 2 * PREVIEW_H]);
            score += horizontal * horizontal + vertical * vertical;
        }
    }
    return score;
}

static void finish_focus_scan(bool complete) {
    if (af.next < 0) return;
    if (set_focus(af.best)) {
        af.reference = complete ? af.best_score : 0;
        if (complete) Serial.printf("AF: focus=%d edge=%u\n", af.best, (unsigned)af.best_score);
    } else {
        af.available = false;
    }
    af.next = -1;
    af.changed_frames = 0;
    af.retry_at = millis() + 1500;
    focusing = false;
}

static void apply_manual_focus() {
    const int delta = focus_delta.exchange(0);
    if (delta == 0) return;
    const int base = af.next >= 0 ? af.best : cam_focus.load();
    if (set_focus(constrain(base + delta, 0, 1023))) {
        af.next = -1;
        af.manual = true;
        focusing = false;
        focus_adjusted = true;
    }
}

static void track_focus(uint32_t score) {
    if (af.manual || !af.available) return;

    if (af.next < 0) {
        if ((int32_t)(millis() - af.retry_at) < 0) return;
        if (af.reference == 0 || score < af.reference * 2 / 3 || score > af.reference * 5 / 3) {
            if (++af.changed_frames < 2 && af.reference != 0) return;
        } else {
            af.changed_frames = 0;
            return;
        }
        af.next = 0;
        af.best = cam_focus;
        af.best_score = score;
        focusing = true;
    } else if (score > af.best_score + af.best_score / 50) {
        af.best = cam_focus;
        af.best_score = score;
    }

    // Одно положение на кадр, с уточнением вокруг лучшего результата.
    static constexpr int positions[] = {16, 176, 336, 496, 656, 816, 976};
    constexpr int coarse_count = sizeof(positions) / sizeof(positions[0]);
    while (af.next < coarse_count + 2) {
        if (af.next == coarse_count) af.fine_center = af.best;
        int pos = af.next < coarse_count ? positions[af.next] :
                  af.fine_center + (af.next == coarse_count ? -48 : 48);
        af.next++;
        pos = constrain(pos, 0, 1023);
        if (pos == cam_focus) continue;
        if (set_focus(pos)) return;
        af.available = false;
        break;
    }
    finish_focus_scan(true);
}

static void cap_poll();

static void refresh_cb(lv_timer_t*) {
    if (saving) {
        cap_poll();
        return;
    }
    if (!preview_active) return;

    const PreviewFrame frame = preview_frame.load();
    if (frame == PreviewFrame::Requested) return;
    if (frame == PreviewFrame::Ready) {
        uint8_t* previous = canvas_buf;
        canvas_buf = work_buf;
        work_buf = previous;
        lv_canvas_set_buffer(canvas, canvas_buf, IMG_W, IMG_H, LV_COLOR_FORMAT_RGB565);
        lv_obj_invalidate(canvas);
    } else if (frame == PreviewFrame::Failed && lbl_status) {
        lv_label_set_text_fmt(lbl_status, "%s %s",
                              LV_SYMBOL_WARNING, lang_str_camera_no_camera());
    }

    const bool now_focusing = focusing;
    if (lbl_status && focus_adjusted.exchange(false)) {
        lv_label_set_text_fmt(lbl_status, "B:%d F:%d", cam_brightness, cam_focus.load());
    } else if (lbl_status && now_focusing != shown_focusing) {
        lv_label_set_text(lbl_status, now_focusing ? lang_str_camera_focusing() : lang_str_camera_ready());
    }
    shown_focusing = now_focusing;
    preview_frame = PreviewFrame::Requested;
    xTaskNotify(pv_task, PREVIEW_REQUEST, eSetBits);
}

static void pv_task_fn(void*) {
    for (;;) {
        uint32_t command;
        xTaskNotifyWait(0, UINT32_MAX, &command, portMAX_DELAY);
        if (command & PREVIEW_STOP) break;

        if (cap_task_alive) {
            preview_frame = PreviewFrame::Idle;
            continue;
        }
        apply_manual_focus();

        uint8_t* fb;
        size_t len;
        bool ok = camera_capture_after(&fb, &len, focus_settled_us);
        if (ok) {
            if (cap_task_alive) {
                camera_release();
                preview_frame = PreviewFrame::Idle;
                continue;
            }
            int w, h;
            ok = jpeg_decode_to_rgb565(fb, len, temp_buf, PREVIEW_H, PREVIEW_W,
                                       PREVIEW_H * 2, 4, &w, &h, true);
            camera_release();
            if (ok) {
                if (!cap_task_alive && af.available && !af.manual) {
                    track_focus(text_edge_score((uint16_t*)temp_buf, w, h));
                }
                scale_image((uint16_t*)temp_buf, w, h, PREVIEW_H,
                            (uint16_t*)work_buf, IMG_W, IMG_H, canvas_stride);
            }
        } else {
            finish_focus_scan(false);
        }
        preview_frame = ok ? PreviewFrame::Ready : PreviewFrame::Failed;
    }

    // Откатить пробное положение перед закрытием, пока задача съёмки ждёт.
    if (!cap_task_alive) finish_focus_scan(false);
    preview_frame = PreviewFrame::Idle;
    pv_stopped = true;
    vTaskDelete(nullptr);
}

static bool start_preview() {
    temp_buf = (uint8_t*)ps_malloc(PREVIEW_W * PREVIEW_H * 2);
    if (!temp_buf) return false;
    af = FocusScan{};
    af.retry_at = millis();
    af.available = camera_set_focus(cam_focus);
    focus_delta = 0;
    focusing = false;
    focus_adjusted = false;
    shown_focusing = false;
    if (af.available) focus_settled_us = esp_timer_get_time() + 20000;

    if (xTaskCreatePinnedToCore(pv_task_fn, "cam_prev", 8192, nullptr, 1, &pv_task, 0) != pdPASS) {
        pv_task = nullptr;
        return false;
    }
    pv_stopped = false;
    preview_active = true;
    refresh_timer = lv_timer_create(refresh_cb, 30, nullptr);
    lv_timer_ready(refresh_timer);
    return true;
}

static char cap_err_reason[48] = "";

// APP1 Exif: orientation 5 swaps X and Y, matching the viewfinder.
static constexpr uint8_t PHOTO_EXIF[] = {
    0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0,
    'I', 'I', 42, 0, 8, 0, 0, 0,
    1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, 5, 0, 0, 0,
    0, 0, 0, 0,
};

static bool save_photo(const uint8_t* jpeg, size_t len, size_t* out_size, const AiPrompt* prompt) {
    if (len < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) return false;

    const int device = storage_get();
    const bool use_sd = device == 1;
    if (!storage_prepare(device)) {
        snprintf(cap_err_reason, sizeof(cap_err_reason), "%s",
                 use_sd ? "microSD недоступна" : "Flash недоступна");
        return false;
    }
    FS& fs = use_sd ? (FS&)SD_MMC : (FS&)LittleFS;
    const size_t expected = len + sizeof(PHOTO_EXIF);
    if (!use_sd && !storage_flash_can_write(expected)) {
        snprintf(cap_err_reason, sizeof(cap_err_reason), "Мало места во флеш");
        Serial.printf("cap: no flash space (%u B free, %u B JPEG)\n",
                      (unsigned)storage_flash_free_bytes(), (unsigned)expected);
        return false;
    }
    Serial.printf("cap: saving %u B to %s\n", (unsigned)len, use_sd ? "SD" : "LittleFS");
    if (!fs.exists("/images") && !fs.mkdir("/images")) {
        snprintf(cap_err_reason, sizeof(cap_err_reason), "%s",
                 use_sd ? "Нет /images на SD" : "Нет /images во флеш");
        return false;
    }

    char ts[16];
    char path[64];
    time_ymdhms(ts, sizeof(ts));
    snprintf(path, sizeof(path), "/images/%s.jpg", ts);
    for (unsigned suffix = 1; fs.exists(path); suffix++) {
        snprintf(path, sizeof(path), "/images/%s_%u.jpg", ts, suffix);
    }

    char partial[72];
    snprintf(partial, sizeof(partial), "%s.tmp", path);
    File f = fs.open(partial, FILE_WRITE);
    if (!f) {
        snprintf(cap_err_reason, sizeof(cap_err_reason), "%s",
                 use_sd ? "Не открыть файл на SD" : "Не открыть файл во флеш");
        return false;
    }
    const bool written = f.write(jpeg, 2) == 2 &&
                         f.write(PHOTO_EXIF, sizeof(PHOTO_EXIF)) == sizeof(PHOTO_EXIF) &&
                         f.write(jpeg + 2, len - 2) == len - 2;
    f.close();

    File completed = written ? fs.open(partial, FILE_READ) : File();
    const bool complete = completed && completed.size() == expected;
    completed.close();
    if (!complete || !fs.rename(partial, path)) {
        fs.remove(partial);
        snprintf(cap_err_reason, sizeof(cap_err_reason), "%s",
                 use_sd ? "Ошибка записи на SD" : "Ошибка записи во флеш");
        return false;
    }
    *out_size = expected;
    Serial.printf("Saved %s (%u B)\n", path, (unsigned)*out_size);
    ai_link_notify_photo(&fs, path, prompt);
    return true;
}

// «Тёплая» камера: гасим через 60 с простоя (camera_app_warm_poll из loop)
static std::atomic<uint32_t> cam_warm_until{0};

static std::atomic<int> cap_stage{-1};
static std::atomic<unsigned> cap_kb{0};
static int64_t shutter_requested_us = 0;
static AiPrompt capture_prompt;
static bool capture_for_ai = false;

static void cap_task_fn(void*) {
    bool ok = false;
    size_t saved = 0;
    unsigned shutter_ms = 0;

    do {
        // Превью может дочитывать свой последний кадр после нажатия OK.
        while (preview_frame == PreviewFrame::Requested) delay(5);
        if (!camera_is_ready()) {
            if (!camera_init()) break;
        }

        apply_manual_focus();
        finish_focus_scan(false);
        cap_stage = 2;
        uint8_t* jpeg;
        size_t len;
        // Готовый кадр годится, если он достаточно свежий и снят после движения линзы.
        const int64_t earliest = std::max(focus_settled_us, shutter_requested_us - 100000);
        if (!camera_capture_after(&jpeg, &len, earliest)) break;
        shutter_ms = (unsigned)((esp_timer_get_time() - shutter_requested_us) / 1000);

        cap_stage = 3;
        ok = save_photo(jpeg, len, &saved, capture_for_ai ? &capture_prompt : nullptr);
        camera_release();
    } while (false);

    if (camera_is_ready()) cam_warm_until = millis() + 60000;
    Serial.printf("cap: ok=%d (%u B, shutter=%u ms, total=%u ms, focus=%d)\n",
                  ok, (unsigned)saved, shutter_ms,
                  (unsigned)((esp_timer_get_time() - shutter_requested_us) / 1000),
                  cam_focus.load());
    cap_kb = (unsigned)(saved / 1024);
    cap_stage = ok ? 4 : 5;
    cap_task_alive = false;
    vTaskDelete(nullptr);
}

bool camera_app_capture_start(const AiPrompt* prompt) {
    if (cap_task_alive || (prompt && ai_link_request_pending())) return false;
    capture_for_ai = prompt != nullptr;
    if (prompt) capture_prompt = *prompt;
    const bool was_active = preview_active;
    preview_active = false;
    cap_err_reason[0] = 0;
    shutter_requested_us = esp_timer_get_time();
    cap_task_alive = true;
    cap_kb = 0;
    cap_stage = 0;
    if (xTaskCreatePinnedToCore(cap_task_fn, "cam_cap", 8192, nullptr,
                                2, nullptr, 1) != pdPASS) {
        cap_task_alive = false;
        cap_stage = -1;
        preview_active = was_active;
        return false;
    }
    return true;
}

int camera_app_capture_poll(unsigned* kb) {
    if (kb) *kb = cap_kb;
    return cap_stage;
}

const char* camera_app_capture_error() {
    return cap_err_reason[0] ? cap_err_reason : lang_str_camera_error();
}

static void release_preview_buffers() {
    if (!pv_stopped || parent_ref) return;
    pv_task = nullptr;
    free(canvas_buf);
    free(work_buf);
    free(temp_buf);
    canvas_buf = work_buf = temp_buf = nullptr;
}

void camera_app_warm_poll() {
    release_preview_buffers();
    const uint32_t until = cam_warm_until;
    if (!until || parent_ref || !pv_stopped || cap_task_alive) return;
    if ((int32_t)(millis() - until) < 0) return;
    cam_warm_until = 0;
    camera_deinit();
    focus_settled_us = 0;
}

void camera_app_open(lv_obj_t* parent) {
    if (parent_ref || open_timer) return;
    if (cap_task_alive || !pv_stopped) {
        lv_obj_t* status = lv_label_create(parent);
        lv_obj_set_style_text_font(status, &lv_font_cyr_14, 0);
        lv_label_set_text(status, lang_str_camera_init());
        lv_obj_center(status);
        open_timer = lv_timer_create([](lv_timer_t* timer) {
            if (cap_task_alive || !pv_stopped) return;
            auto* status = (lv_obj_t*)lv_timer_get_user_data(timer);
            lv_obj_t* parent = lv_obj_get_parent(status);
            lv_timer_del(timer);
            open_timer = nullptr;
            lv_obj_delete(status);
            camera_app_open(parent);
        }, 30, status);
        return;
    }
    release_preview_buffers();
    parent_ref = parent;
    preview_active = false;
    saving = false;
    cam_brightness = 0;
    preview_fill = false;
    cam_warm_until = 0;   // камера под управлением приложения — не глушим

    lv_obj_set_style_bg_color(parent, lv_color_hex(0x000000), 0);

    // Canvas — во весь экран (видоискатель без шапки).
    // Создаётся ДО статуса/плашек — они лежат поверх (z-order LVGL).
    // Два буфера: canvas_buf (показывается) и work_buf (пишет воркер) —
    // они меняются местами без копирования.
    canvas_stride = lv_draw_buf_width_to_stride(IMG_W, LV_COLOR_FORMAT_RGB565);
    size_t canvas_size = canvas_stride * IMG_H;
    canvas_buf = (uint8_t*)ps_malloc(canvas_size);
    if (!canvas_buf) canvas_buf = (uint8_t*)malloc(canvas_size);
    work_buf = (uint8_t*)ps_malloc(canvas_size);
    if (!work_buf) work_buf = (uint8_t*)malloc(canvas_size);
    if (!canvas_buf || !work_buf) {
        // Статуса ещё нет — просто выходим
        if (canvas_buf) { free(canvas_buf); canvas_buf = nullptr; }
        if (work_buf) { free(work_buf); work_buf = nullptr; }
        return;
    }
    memset(canvas_buf, 0, canvas_size);
    memset(work_buf, 0, canvas_size);

    canvas = lv_canvas_create(parent);
    lv_canvas_set_buffer(canvas, canvas_buf, IMG_W, IMG_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_align(canvas, LV_ALIGN_TOP_MID, 0, 0);

    // Status — тёмная «таблетка» поверх картинки (читается на любом кадре)
    lbl_status = lv_label_create(parent);
    lv_label_set_text_fmt(lbl_status, "%s %s",
                          LV_SYMBOL_REFRESH, lang_str_camera_init());
    lv_obj_set_style_text_color(lbl_status, lv_color_white(), 0);
    lv_obj_set_style_text_font(lbl_status, &lv_font_cyr_14, 0);
    lv_obj_set_style_bg_color(lbl_status, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(lbl_status, LV_OPA_60, 0);
    lv_obj_set_style_radius(lbl_status, 8, 0);
    lv_obj_set_style_pad_all(lbl_status, 4, 0);
    lv_obj_align(lbl_status, LV_ALIGN_TOP_MID, 0, 8);

    // Подсказка по кнопкам внизу — интерфейс понятен без инструкции.
    // OK — снимок, ▲▼ — яркость, ◄► — фокус, долгое нажатие — режим кадра.
    lv_obj_t* help = lv_label_create(parent);
    // Стрелки — DejaVu U+2190..2193 (есть в шрифте), не LV_SYMBOL_*:
    // последние (0xF046..0xF049) в шрифт не входят и дали бы квадраты □.
    lv_label_set_text(help,
                      LV_SYMBOL_IMAGE " OK снимок   "
                      "↑ ↓ яркость   "
                      "← → фокус");
    lv_obj_set_style_text_color(help, lv_color_white(), 0);
    lv_obj_set_style_text_font(help, &lv_font_cyr_12, 0);
    lv_obj_set_style_bg_color(help, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(help, LV_OPA_60, 0);
    lv_obj_set_style_radius(help, 8, 0);
    lv_obj_set_style_pad_all(help, 4, 0);
    lv_obj_align(help, LV_ALIGN_BOTTOM_MID, 0, -6);

    // Init camera
    if (!camera_init()) {
        lv_label_set_text_fmt(lbl_status, "%s %s",
                              LV_SYMBOL_WARNING, lang_str_camera_failed());
        return;
    }

    camera_set_brightness(cam_brightness);
    if (!start_preview()) {
        lv_label_set_text(lbl_status, lang_str_camera_failed());
        return;
    }
    lv_label_set_text_fmt(lbl_status, "%s %s  |  B:%d F:%d",
                          LV_SYMBOL_IMAGE, lang_str_camera_ready(),
                          cam_brightness, cam_focus.load());
}

static void preview_teardown() {
    if (!parent_ref) return;
    if (refresh_timer) {
        lv_timer_del(refresh_timer);
        refresh_timer = nullptr;
    }
    if (toast_timer) {
        lv_timer_del(toast_timer);
        toast_timer = nullptr;
    }
    if (pv_task && !pv_stopped) xTaskNotify(pv_task, PREVIEW_STOP, eSetBits);
    if (camera_is_ready()) cam_warm_until = millis() + 60000;

    // Воркер может ещё декодировать кадр. Буферы освободит warm_poll.
    if (canvas) lv_obj_delete(canvas);
    parent_ref = nullptr;
    lbl_status = nullptr;
    canvas = nullptr;
    preview_active = false;
    saving = false;
    release_preview_buffers();
}

void camera_shutdown() {
    preview_teardown();
    while (!pv_stopped || cap_task_alive) delay(5);
    camera_deinit();
}

void camera_app_close() {
    if (open_timer) {
        lv_timer_del(open_timer);
        open_timer = nullptr;
    }
    preview_teardown();
    toast = nullptr;
    toast_lbl = nullptr;
}

static int last_cap_stage = -1;

static void toast_hide_delayed(uint32_t delay_ms) {
    if (toast_timer) lv_timer_del(toast_timer);
    toast_timer = lv_timer_create([](lv_timer_t* timer) {
        lv_timer_del(timer);
        toast_timer = nullptr;
        toast_hide();
    }, delay_ms, nullptr);
}

// Завершение съёмки: вернуть управление и предпросмотр, спрятать плашку позже
static void finish_capture() {
    saving = false;
    last_cap_stage = -1;
    preview_active = true;          // превью сразу живо, плашка поверх
    toast_hide_delayed(2000);
}

// Опрос этапов cap_task; вызывается из refresh_cb, пока saving.
static void cap_poll() {
    unsigned kb = 0;
    int st = camera_app_capture_poll(&kb);
    if (st == last_cap_stage) return;   // этап не менялся — не трогаем плашку
    last_cap_stage = st;

    switch (st) {
        case 1:
            toast_set(lang_str_camera_focusing(), lv_color_hex(0x2C6FBF));
            if (lbl_status) lv_label_set_text_fmt(lbl_status, "%s %s",
                                LV_SYMBOL_REFRESH, lang_str_camera_focusing());
            break;
        case 2:
            toast_set(lang_str_camera_shooting(), lv_color_hex(0x2C6FBF));
            if (lbl_status) lv_label_set_text_fmt(lbl_status, "%s %s",
                                LV_SYMBOL_REFRESH, lang_str_camera_shooting());
            break;
        case 3:
            // Кадр УЖЕ снят — можно перестать держать камеру, идёт сохранение.
            toast_set("Снято! Сохранение…", lv_color_hex(0x1B7F3B));
            if (lbl_status) lv_label_set_text_fmt(lbl_status, "%s %s",
                                LV_SYMBOL_OK, "Снято, сохранение…");
            break;
        case 4: {
            char t[64];
            snprintf(t, sizeof(t), "%s (%u KB)",
                     lang_str_camera_captured(), kb);
            toast_set(t, lv_color_hex(0x1B7F3B));
            if (lbl_status) lv_label_set_text_fmt(lbl_status, "%s OK! (%u KB)",
                                LV_SYMBOL_OK, kb);
            finish_capture();
            break;
        }
        case 5:
            toast_set(camera_app_capture_error(), lv_color_hex(0xB33A3A));
            if (lbl_status)
                lv_label_set_text_fmt(lbl_status, "%s %s",
                    LV_SYMBOL_WARNING, camera_app_capture_error());
            finish_capture();
            break;
        default:   // 0 = инициализация
            break;
    }
}

void camera_app_button(int button_id, int event) {
    // Долгое нажатие любой кнопки навигации (OK-long перехватывает main —
    // выход из приложения): переключение режима превью
    // «во всю ширину» (кроп сверху/снизу) ⇄ «весь кадр» (поля по бокам).
    if (!preview_active || saving) return;

    if (event == BTN_EVENT_LONG_PRESSED) {
        if (button_id == BTN_ID_OK) return;
        preview_fill = !preview_fill;
        toast_set(preview_fill ? lang_str_camera_mode_fill()
                               : lang_str_camera_mode_fit(),
                  lv_color_hex(0x3A3A3A));
        toast_hide_delayed(1500);
        return;
    }

    if (event != BTN_EVENT_CLICKED) return;

    if (button_id == BTN_ID_OK) {
        // Запустить съёмку в ФОНЕ (cap_task на ядре 1) — UI не замирает.
        // Этапы обновляются в refresh_cb → cap_poll.
        last_cap_stage = -1;
        toast_set(lang_str_camera_shooting(), lv_color_hex(0x2C6FBF));
        if (toast_timer) { lv_timer_del(toast_timer); toast_timer = nullptr; }
        saving = true;
        if (!camera_app_capture_start()) {
            saving = false;
            preview_active = true;
            toast_set(lang_str_camera_error(), lv_color_hex(0xB33A3A));
            toast_hide_delayed(1500);
            return;
        }
        // cap_poll продолжит: плашки этапов + «Снято» по готовности
    } else if (button_id == BTN_ID_UP) {
        // Яркость +
        if (cam_brightness < 2) {
            cam_brightness++;
            camera_set_brightness(cam_brightness);
            if (lbl_status)
                lv_label_set_text_fmt(lbl_status, "B:%d F:%d",
                                      cam_brightness, cam_focus.load());
        }
    } else if (button_id == BTN_ID_DOWN) {
        // Яркость -
        if (cam_brightness > -2) {
            cam_brightness--;
            camera_set_brightness(cam_brightness);
            if (lbl_status)
                lv_label_set_text_fmt(lbl_status, "B:%d F:%d",
                                      cam_brightness, cam_focus.load());
        }
    } else if (button_id == BTN_ID_RIGHT || button_id == BTN_ID_LEFT) {
        const int step = button_id == BTN_ID_RIGHT ? 32 : -32;
        focus_delta.fetch_add(step);
    }
}

bool camera_viewfinder_open(lv_obj_t* parent) {
    if (!parent) return false;

    if (cap_task_alive || parent_ref || !pv_stopped) return false;
    release_preview_buffers();

    parent_ref = parent;
    vf_mode = true;
    preview_fill = false;
    lbl_status = nullptr;
    preview_active = false;
    saving = false;
    cam_warm_until = 0;   // камера под управлением видоискателя — не глушим

    canvas_stride = lv_draw_buf_width_to_stride(IMG_W, LV_COLOR_FORMAT_RGB565);
    size_t canvas_size = canvas_stride * IMG_H;
    canvas_buf = (uint8_t*)ps_malloc(canvas_size);
    if (!canvas_buf) canvas_buf = (uint8_t*)malloc(canvas_size);
    work_buf = (uint8_t*)ps_malloc(canvas_size);
    if (!work_buf) work_buf = (uint8_t*)malloc(canvas_size);
    if (!canvas_buf || !work_buf) {
        camera_viewfinder_close();
        return false;
    }
    memset(canvas_buf, 0, canvas_size);
    memset(work_buf, 0, canvas_size);

    canvas = lv_canvas_create(parent);
    lv_canvas_set_buffer(canvas, canvas_buf, IMG_W, IMG_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_align(canvas, LV_ALIGN_TOP_MID, 0, 0);

    if (!camera_init()) {
        camera_viewfinder_close();
        return false;
    }

    if (!start_preview()) {
        camera_viewfinder_close();
        return false;
    }
    return true;
}

void camera_viewfinder_close() {
    if (!vf_mode) return;
    preview_teardown();
    vf_mode = false;
}

void camera_viewfinder_resume() {
    // После снимка (cap_task закончил) снова показывать кадры
    if (vf_mode && cap_stage >= 4) preview_active = true;
}

bool camera_viewfinder_active() {
    return vf_mode;
}
