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
#include <JPEGENC.h>
#include <FS.h>
#include <LittleFS.h>
#include <SD_MMC.h>

#define SCREEN_W 320
#define SCREEN_H 240
#define IMG_W SCREEN_W
#define IMG_H SCREEN_H        // превью во весь экран; шапка/подсказки — поверх
#define AF_W 400              // буфер превью и метрики AF = 1/4 UXGA
#define AF_H 300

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

static int cam_brightness = 0;   // -2..2
static int cam_focus = 512;      // 0..1023
static bool preview_fill = true; // true = во всю ширину (кроп сверху/снизу),
                                 // false = весь кадр (чёрные поля по бокам)

// --- Декод превью в отдельной задаче (core 0) ---
// Декод 1/4 UXGA занимает ~100+ мс. Раньше он шёл в потоке LVGL — каждый тик
// таймера «замораживал» интерфейс (кнопки/плашки отставали). Теперь LVGL только
// выдаёт кадр воркеру и показывает готовый буфер (смена указателя, без копий),
// а JPEGDEC + scale идут на втором ядре.
static TaskHandle_t pv_task = nullptr;
static volatile bool pv_stop = false;
static uint8_t* work_buf = nullptr;          // второй canvas-буфер: сюда пишет воркер
static volatile bool job_ready = false;      // кадр выдан воркеру (fb у воркера)
static volatile bool job_done = false;       // work_buf готов к показу
static uint8_t* job_fb = nullptr;
static size_t job_len = 0;
static portMUX_TYPE pv_mux = portMUX_INITIALIZER_UNLOCKED;

// Транспонирование (оси X/Y swapped — сенсор физически повёрнут) +
// вписывание (fit) или заполнение экрана (fill) с сохранением пропорций.
// fill: картинка идёт во всю ширину, лишнее сверху/снизу обрезается по центру.
static void scale_image(const uint16_t* src, int src_w, int src_h, int src_stride,
                        uint16_t* dst, int dst_w, int dst_h, uint32_t dst_stride) {
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return;

    // Очистить весь canvas — фон под полями (в fill не виден)
    memset(dst, 0, (size_t)dst_stride * dst_h);

    // Транспонированный размер: ширина = высота src, высота = ширина src
    int t_w = src_h;
    int t_h = src_w;

    // fit  = минимум из масштабов (вписать целиком, поля по бокам)
    // fill = максимум (во весь экран, кроп по центру)
    int32_t scale_w = ((int32_t)dst_w << 16) / t_w;
    int32_t scale_h = ((int32_t)dst_h << 16) / t_h;
    int32_t scale = preview_fill
        ? (scale_w > scale_h ? scale_w : scale_h)
        : (scale_w < scale_h ? scale_w : scale_h);

    int out_w = (int)(((int64_t)t_w * scale) >> 16);
    int out_h = (int)(((int64_t)t_h * scale) >> 16);
    if (out_w < 1) out_w = 1;
    if (out_h < 1) out_h = 1;

    // Центрирование; при fill координаты отрицательные — кадрируем
    int x0 = (dst_w - out_w) / 2;
    int y0 = (dst_h - out_h) / 2;
    int dy0 = y0 < 0 ? -y0 : 0;
    int dy1 = out_h;
    if (y0 + out_h > dst_h) dy1 = dst_h - y0;
    int dx0 = x0 < 0 ? -x0 : 0;
    int dx1 = out_w;
    if (x0 + out_w > dst_w) dx1 = dst_w - x0;
    if (dy0 >= dy1 || dx0 >= dx1) return;

    // Строка dst ↔ столбец src, столбец dst ↔ строка src (транспонирование)
    int32_t sx_step = ((int32_t)src_w << 16) / out_h;   // dy → src_x
    int32_t sy_step = ((int32_t)src_h << 16) / out_w;   // dx → src_y

    for (int dy = dy0; dy < dy1; dy++) {
        uint16_t* dst_row = (uint16_t*)((uint8_t*)dst + (size_t)(y0 + dy) * dst_stride) + x0;
        int32_t sx_fixed = dy * sx_step;

        for (int dx = dx0; dx < dx1; dx++) {
            int32_t src_x = sx_fixed >> 16;
            int32_t src_y = ((int32_t)dx * sy_step) >> 16;

            if (src_x >= src_w) src_x = src_w - 1;
            if (src_y >= src_h) src_y = src_h - 1;

            // Шаг строки буфера (src_stride) может отличаться от ширины кадра
            // (src_w): temp_buf зарезервирован на AF_W пикселей, а реальная
            // ширина кадра после декода меньше (напр. HD → 320 при AF_W=400).
            // Раньше читали по src_w — строки «съезжали» → шум в превью.
            dst_row[dx] = src[src_y * src_stride + src_x];
        }
    }
}

// --- Preview timer: только выдача кадров и показ готового (декод — в pv_task_fn) ---
static void cap_poll();   // опрос этапов фоновой съёмки (определён ниже)
static void refresh_cb(lv_timer_t* timer) {
    if (!parent_ref || !canvas || !canvas_buf) return;

    // Во время фоновой съёмки превью не выдаём — только опрашиваем этапы
    if (saving) {
        cap_poll();
        return;
    }

    if (!preview_active) return;

    // 1) Готовый кадр воркера: показать его и решить, выдавать ли новый.
    //    Всё в одном критическом участке — иначе гонка «ready сброшен,
    //    а done ещё не виден» привела бы к выдаче нового кадра поверх
    //    не показанного (рваная картинка).
    bool done = false;
    bool issue = false;
    portENTER_CRITICAL(&pv_mux);
    done = job_done;
    if (done) job_done = false;
    issue = !job_ready && !job_done;
    portEXIT_CRITICAL(&pv_mux);

    if (done) {
        // Поменять показываемый и рабочий буферы местами (без копирования)
        uint8_t* tmp = canvas_buf;
        canvas_buf = work_buf;
        work_buf = tmp;
        lv_canvas_set_buffer(canvas, canvas_buf, IMG_W, IMG_H, LV_COLOR_FORMAT_RGB565);
        lv_obj_invalidate(canvas);
    }

    if (!issue) return;

    // 2) Снять свежий кадр и отдать воркеру
    uint8_t* jpeg_buf = nullptr;
    size_t jpeg_len = 0;
    if (!camera_capture(&jpeg_buf, &jpeg_len)) {
        if (lbl_status)
            lv_label_set_text_fmt(lbl_status, "%s %s",
                                  LV_SYMBOL_WARNING, lang_str_camera_no_camera());
        return;
    }

    portENTER_CRITICAL(&pv_mux);
    job_fb = jpeg_buf;
    job_len = jpeg_len;
    job_ready = true;
    portEXIT_CRITICAL(&pv_mux);
    if (pv_task) xTaskNotifyGive(pv_task);
}

// Дождаться, пока воркер закончит текущий кадр: он держит fb камеры
// и использует temp_buf. Нужно перед автофокусом/снимком.
static void wait_preview_idle() {
    uint32_t t0 = millis();
    while (job_ready && millis() - t0 < 1500) {
        delay(10);
    }
}

// Воркер превью: core 0. Декодирует кадр (1/4 UXGA) и пишет в work_buf.
static void pv_task_fn(void* arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30));
        if (pv_stop) break;

        uint8_t* fb = nullptr;
        size_t len = 0;
        bool have = false;

        portENTER_CRITICAL(&pv_mux);
        if (job_ready) { fb = job_fb; len = job_len; have = true; }
        portEXIT_CRITICAL(&pv_mux);
        if (!have) continue;

        int dw = 0, dh = 0;
        bool ok = jpeg_decode_to_rgb565(fb, len, temp_buf,
                                        AF_W, AF_H, AF_W * 2, 4, &dw, &dh);
        camera_release();   // fb можно вернуть сразу после декода
        if (ok && dw > 0 && dh > 0) {
            scale_image((uint16_t*)temp_buf, dw, dh, AF_W,
                        (uint16_t*)work_buf, IMG_W, IMG_H, canvas_stride);
        }

        portENTER_CRITICAL(&pv_mux);
        job_ready = false;  // temp_buf и fb снова свободны
        job_done  = true;
        portEXIT_CRITICAL(&pv_mux);
    }

    // Остановка: если кадр был взят, но не обработан — вернуть fb
    bool leak = false;
    portENTER_CRITICAL(&pv_mux);
    leak = job_ready;
    if (leak) job_ready = false;
    portEXIT_CRITICAL(&pv_mux);
    if (leak) camera_release();

    pv_task = nullptr;
    vTaskDelete(nullptr);
}

// --- Контрастный автофокус (CDAF) ---
// Перебираем позиции фокус-мотора, меряем резкость (сумма модулей
// горизонтального/вертикального градиента яркости) на кадре 1/4 UXGA.
// Кадр обязателен свежий — снятый уже после установки DAC.
static uint64_t af_since_ms = 0;
static uint32_t last_af_sharp = 0;   // резкость последнего удачного перебора
static bool focus_learned = false;    // был хотя бы один настоящий AF

static inline int af_luma(uint16_t p) {
    // приближение яркости из RGB565: 3*R + 6*Г + 1*B
    return (int)(((p >> 11) & 31) * 3 + ((p >> 5) & 63) * 6 + (p & 31));
}

// Кадр: fresh=true — ждём кадр, снятый ПОСЛЕ последней установки фокуса
// (иначе можно поймать кадр, экспонировавшийся пока мотор ехал — метрика
// и сам снимок будут «от старого фокуса»); fresh=false — мотор не двигали,
// берём готовый кадр сразу (обычный кадр fb_count=2 свежий на ≤1 период).
static uint32_t measure_sharpness(bool fresh = true) {
    uint8_t* jbuf = nullptr;
    size_t jlen = 0;
    bool got = fresh ? camera_capture_after(&jbuf, &jlen, af_since_ms)
                     : camera_capture(&jbuf, &jlen);
    if (!got) return 0;

    int dw = 0, dh = 0;
    bool ok = jpeg_decode_to_rgb565(jbuf, jlen, temp_buf,
                                    AF_W, AF_H, AF_W * 2, 4, &dw, &dh);
    camera_release();
    if (!ok || dw < 8 || dh < 8) return 0;

    uint32_t sum = 0;
    for (int y = 1; y < dh - 1; y++) {
        const uint16_t* row  = (const uint16_t*)(temp_buf + (size_t)y * AF_W * 2);
        const uint16_t* prow = (const uint16_t*)(temp_buf + (size_t)(y - 1) * AF_W * 2);
        for (int x = 1; x < dw - 1; x++) {
            int d = af_luma(row[x]) * 2 - af_luma(row[x - 1]) - af_luma(prow[x]);
            if (d < 0) d = -d;
            sum += (uint32_t)d;
        }
    }
    return sum;
}

// Полный проход: грубый перебор всего хода мотора + точная подстройка.
// ~2-2.5 с. Возвращает позицию лучшей резкости.
// fast=true — быстрый проход только вокруг прошлой позиции (~0.7 с);
// если пик оказался на краю окна (фокус уехал) — полный проход.
static int run_autofocus(int start_pos, bool fast = false) {
    if (!camera_is_ready() || !temp_buf) return start_pos;

    int at = start_pos;   // где мотор сейчас (для пропуска ожидания свежего кадра)

    if (fast) {
        static const int NEAR[5] = {0, -32, 32, -64, 64};
        int best = start_pos;
        uint32_t bestm = 0;
        bool at_edge = false;
        for (int i = 0; i < 5; i++) {
            int p = start_pos + NEAR[i];
            if (p < 0 || p > 1023) continue;
            bool moved = (p != at);
            if (moved) {
                camera_set_focus(p);
                at = p;
                delay(5);
            }
            af_since_ms = millis();
            uint32_t m = measure_sharpness(moved);
            if (m > bestm) { bestm = m; best = p; at_edge = (NEAR[i] != 0 && abs(NEAR[i]) == 64); }
        }
        if (bestm == 0) {                       // кадров нет — фокус не трогаем
            camera_set_focus(start_pos);
            return start_pos;
        }
        if (!at_edge) {                         // пик внутри окна — этого достаточно
            camera_set_focus(best);
            focus_learned = true;
            last_af_sharp = bestm;
            Serial.printf("AF fast: pos=%d sharp=%u\n", best, bestm);
            return best;
        }
        Serial.println("AF fast: edge hit, full sweep");
    }

    static const int COARSE[8] = {32, 160, 288, 416, 544, 672, 800, 928};
    int best = start_pos;
    uint32_t bestm = 0;

    for (int i = 0; i < 8; i++) {
        bool moved = (COARSE[i] != at);
        if (moved) {
            camera_set_focus(COARSE[i]);
            at = COARSE[i];
            delay(5);                     // мотору на сдвиг
        }
        af_since_ms = millis();           // кадр должен начаться позже
        uint32_t m = measure_sharpness(moved);
        if (m > bestm) { bestm = m; best = COARSE[i]; }
    }

    // Ни одного валидного кадра — текущий фокус не трогаем
    if (bestm == 0) {
        Serial.println("AF: no frames, keep current focus");
        camera_set_focus(start_pos);
        return start_pos;
    }

    const int FINE[4] = {best - 64, best - 32, best + 32, best + 64};
    for (int i = 0; i < 4; i++) {
        int p = FINE[i];
        if (p < 0 || p > 1023) continue;
        bool moved = (p != at);
        if (moved) {
            camera_set_focus(p);
            at = p;
            delay(5);
        }
        af_since_ms = millis();
        uint32_t m = measure_sharpness(moved);
        if (m > bestm) { bestm = m; best = p; }
    }

    camera_set_focus(best);
    focus_learned = true;
    last_af_sharp = bestm;
    Serial.printf("AF done: pos=%d sharp=%u\n", best, bestm);
    return best;
}

// --- Быстрая проверка фокуса перед снимком ---
// Перебор каждый раз — 0.7–2.6 с, в течение которых камеру нельзя двигать.
// Проверяем дешевле:
//   1) резкость на текущей позиции ≥ 80% от последнего удачного AF — 1 кадр;
//   2) резкость не та (другая дистанция) — локальный пик ±64: 3 кадра,
//      все три на одной и той же сцене, содержимое кадра не влияет;
//   3) пик не найден — настоящий перебор (fast; по краю окна — полный).
// Первый кадр после включения — всегда настоящий перебор (базы ещё нет).
static int ensure_focus_inner() {
    if (!camera_is_ready() || !temp_buf) return cam_focus;
    if (!focus_learned) return run_autofocus(cam_focus, /*fast=*/true);

    // 1) Обычно дистанция не менялась — один кадр и готово
    if (last_af_sharp > 0) {
        af_since_ms = millis();
        uint32_t m = measure_sharpness(/*fresh=*/false);   // мотор не двигали
        // 64-битно: суммы резкости бывают до ~10^8, ×100 переполнил бы uint32
        if ((uint64_t)m * 100 >= (uint64_t)last_af_sharp * 80) {
            Serial.printf("AF skip: pos=%d sharp=%u/%u\n",
                          cam_focus, m, last_af_sharp);
            return cam_focus;
        }
    }

    // 2) Локальный пик ±64 на текущей сцене
    static const int P[3] = {0, -64, 64};
    uint32_t ms[3] = {0, 0, 0};
    int at = cam_focus;
    for (int i = 0; i < 3; i++) {
        int p = cam_focus + P[i];
        if (p < 0 || p > 1023) continue;
        bool moved = (p != at);
        if (moved) {
            camera_set_focus(p);
            at = p;
            delay(5);
        }
        af_since_ms = millis();
        ms[i] = measure_sharpness(moved);
    }
    camera_set_focus(cam_focus);
    if (ms[0] > 0 && ms[0] >= ms[1] && ms[0] >= ms[2]) {
        last_af_sharp = ms[0];   // сцена могла смениться — база обновлена
        Serial.printf("AF skip(peak): pos=%d %u >= %u,%u\n",
                      cam_focus, ms[0], ms[1], ms[2]);
        return cam_focus;
    }

    // 3) Фокус уехал — настоящий перебор
    return run_autofocus(cam_focus, /*fast=*/true);
}

// Обёртка с таймингом: «сколько на самом деле ждал АФ» — главный вопрос
// при жалобах на долгую съёмку (логи видны в pio device monitor).
static int ensure_focus() {
    if (!camera_is_ready() || !temp_buf) return cam_focus;
    uint32_t t0 = millis();
    int pos = ensure_focus_inner();
    Serial.printf("AF: pos=%d, %u ms\n", pos, (unsigned)(millis() - t0));
    return pos;
}

// --- JPEGENC: запись напрямую в открытый File ---
static File* enc_file = nullptr;
static bool enc_write_err = false;  // true, если диск переполнился в середине записи

static void* enc_open_cb(const char* /*name*/) {
    return enc_file;  // File уже открыт до вызова JPEGENC::open()
}
static int32_t enc_write_cb(JPEGE_FILE* f, uint8_t* buf, int32_t len) {
    File* fp = (File*)f->fHandle;
    if (!fp) { enc_write_err = true; return 0; }
    int32_t written = (int32_t)fp->write(buf, (size_t)len);
    if (written != len) enc_write_err = true;  // короткая запись = нет места
    return written;
}
static int32_t enc_read_cb(JPEGE_FILE*, uint8_t*, int32_t) {
    return 0;  // при кодировании не читаем
}
static int32_t enc_seek_cb(JPEGE_FILE* f, int32_t pos) {
    File* fp = (File*)f->fHandle;
    return fp && fp->seek((uint32_t)pos) ? pos : -1;
}

// Причина последней ошибки/состояния сохранения — показываем на экране
// (у пользователя нет USB-лога). Пусто = всё ок (правильный поворот).
static char cap_err_reason[48] = "";

// Сохранить фото. Сначала — с правильной ориентацией (JPEG → RGB565 →
// транспонирование → повторное кодирование). Если тяжёлый путь падает
// (нет PSRAM/декод/кодирование) — запасной вариант: сырой JPEG как есть,
// чтобы фото ВСЕГДА получилось (ориентация тогда не выправлена).
static bool save_photo(const uint8_t* jpeg_data, size_t jpeg_len, size_t* out_size) {
    uint32_t t0 = millis();
    FS* fs;
    size_t free_bytes;

    switch (storage_get())
    {
        case 0:
            fs = &LittleFS;
            free_bytes = LittleFS.totalBytes() - LittleFS.usedBytes();
        break;

        case 1:
            fs = &SD_MMC;
            free_bytes = SD_MMC.totalBytes() - SD_MMC.usedBytes();
        break;
    }

    if (!fs->exists("/images")) {
        fs->mkdir("/images");
    }

    // Имя файла от часов (время присылает телефон); без localtime() —
    // он падал в newlib-замке, см. time_service.h
    char ts[16];
    char path[64];
    time_ymdhms(ts, sizeof(ts));
    snprintf(path, sizeof(path), "/images/%s.jpg", ts);

    // --- Путь 1: правильная ориентация (декод + транспонирование + кодирование) ---
    int src_w = 0, src_h = 0;
    if (jpeg_open(jpeg_data, jpeg_len, &src_w, &src_h)) {
        int out_w = src_h;
        int out_h = src_w;
        size_t buf_size = (size_t)out_w * out_h * 2;
        uint16_t* tbuf = (uint16_t*)ps_malloc(buf_size);
        if (tbuf) {
            memset(tbuf, 0, buf_size);
            bool decoded = jpeg_decode_to_rgb565(jpeg_data, jpeg_len,
                                                 (uint8_t*)tbuf, out_w, out_h,
                                                 out_w * 2, 0, nullptr, nullptr, true);
            if (decoded) {
                File f = fs->open(path, FILE_WRITE);
                if (f) {
                    static JPEGENC jpg;   // ~4KB — в статике, не на стеке
                    JPEGENCODE enc;
                    bool ok = false;
                    enc_file = &f;
                    enc_write_err = false;
                    if (jpg.open(path, enc_open_cb, nullptr, enc_read_cb,
                                 enc_write_cb, enc_seek_cb) == JPEGE_SUCCESS) {
                        // Q_HIGH + 4:4:4 — и резко, и с полным цветом (4:2:0 «мазал» цвет →
                        // воспринималось как «качество кал»). UXGA разрешение
                        // уже даёт детали; 4:4:4 + Q_HIGH быстрее, чем Q_BEST.
                        if (jpg.encodeBegin(&enc, out_w, out_h, JPEGE_PIXEL_RGB565,
                                            JPEGE_SUBSAMPLE_444, JPEGE_Q_HIGH) == JPEGE_SUCCESS) {
                            jpg.addFrame(&enc, (uint8_t*)tbuf, out_w * 2);
                            int32_t total = jpg.close();
                            ok = total > 0 && !enc_write_err;
                            if (ok && out_size) *out_size = (size_t)total;
                        }
                    }
                    enc_file = nullptr;
                    f.close();
                    free(tbuf);
                    if (ok) {
                        cap_err_reason[0] = 0;   // всё ок, поворот правильный
                        Serial.printf("Saved %s (%u B, %ux%u, %u ms)\n", path,
                                      out_size ? (unsigned)*out_size : 0u,
                                      out_w, out_h, (unsigned)(millis() - t0));
                        ai_link_notify_photo(fs, path);
                        return true;
                    }
                    fs->remove(path);   // битый/недописанный — уберём
                } else {
                    snprintf(cap_err_reason, sizeof(cap_err_reason), "не открыть файл");
                }
            } else {
                snprintf(cap_err_reason, sizeof(cap_err_reason), "декод не прошёл");
                free(tbuf);
            }
        } else {
            snprintf(cap_err_reason, sizeof(cap_err_reason), "нет PSRAM");
        }
    }

    // --- Путь 2 (запасной): сырой JPEG как есть — фото всегда получается ---
    if (free_bytes < jpeg_len + 65536) {
        snprintf(cap_err_reason, sizeof(cap_err_reason), "нет места");
        Serial.printf("save: no space (%u free)\n", (unsigned)free_bytes);
        return false;
    }
    File f = fs->open(path, FILE_WRITE);
    if (!f) {
        snprintf(cap_err_reason, sizeof(cap_err_reason), "не открыть файл");
        return false;
    }
    size_t wr = f.write(jpeg_data, jpeg_len);
    f.close();
    if (wr != jpeg_len) {
        fs->remove(path);
        snprintf(cap_err_reason, sizeof(cap_err_reason), "нет места");
        return false;
    }
    if (out_size) *out_size = wr;
    // Ориентация не выправлена — телефон повернёт при показе/передаче в ИИ
    snprintf(cap_err_reason, sizeof(cap_err_reason), "поворот в приложении");
    Serial.printf("Saved raw %s (%u B, %u ms) — rotated in app\n",
                  path, (unsigned)wr, (unsigned)(millis() - t0));
    ai_link_notify_photo(fs, path);
    return true;
}

// --- Снимок из другого приложения (кнопка «Сфоткать» в чате «ИИ») ---
// Приложение камеры закрыто: если камера не «тёплая» — поднимаем её на
// время снимка, проверяем/гоняем тот же AF и сохраняем тем же save_photo.
//
// Всё выполняется в ОТДЕЛЬНОЙ задаче с большим стеком на ядре 1: раньше
// цепочка шла в loopTask (8 КБ, ядро 0) и перезагружала консоль, плюс
// LVGL на несколько секунд замирал. LVGL только опрашивает cap_stage.

// «Тёплая» камера: гасим через 60 с простоя (camera_app_warm_poll из loop)
static volatile uint32_t cam_warm_until = 0;

static volatile int      cap_stage = -1;   // -1 нет; 0..3 идёт; 4 успех; 5 ошибка
static volatile unsigned cap_kb = 0;
static volatile bool     cap_task_alive = false;

static void cap_task_fn(void*) {
    bool ok = false;
    bool tmp_here = false;
    unsigned kb = 0;
    uint32_t t0 = millis();

    Serial.println("cap: start");
    cap_stage = 0;   // инициализация
    cap_err_reason[0] = 0;   // сброс причины прошлой ошибки

    do {
        if (!camera_is_ready()) {
            if (!camera_init()) break;
        }
        if (!temp_buf) {
            temp_buf = (uint8_t*)ps_malloc(AF_W * AF_H * 2);
            if (!temp_buf) break;
            tmp_here = true;
        }

        cap_stage = 1;   // фокус: быстрая проверка, иначе перебор
        cam_focus = ensure_focus();

        cap_stage = 2;   // экспозиция: кадр ТОЛЬКО после осадки мотора —
                         // fb мог быть снят, пока фокус ехал к лучшей позиции,
                         // и тогда фото выходит мыльным
        delay(15);       // осадка VCM
        uint64_t fresh_ms = millis();
        uint8_t* jb = nullptr;
        size_t jl = 0;
        if (!camera_capture_after(&jb, &jl, fresh_ms)) break;

        // Кадр снят — с этого момента камеру можно двигать, идёт сохранение
        cap_stage = 3;
        size_t saved = 0;
        ok = save_photo(jb, jl, &saved);   // внутри ставит фото в очередь ИИ
        camera_release();
        kb = (unsigned)(saved / 1024);
    } while (0);

    if (tmp_here && temp_buf) { free(temp_buf); temp_buf = nullptr; }
    // Камеру НЕ гасим: 60 с «тёплой» — повторный снимок без camera_init
    // (~0.5–1 с экономии). Гасит camera_app_warm_poll() из loop().
    if (camera_is_ready()) cam_warm_until = millis() + 60000;

    cap_kb = kb;
    cap_stage = ok ? 4 : 5;
    cap_task_alive = false;
    Serial.printf("cap: done ok=%d (%u KB, %u ms)\n",
                  ok ? 1 : 0, kb, (unsigned)(millis() - t0));
    vTaskDelete(nullptr);
}

bool camera_app_capture_start() {
    if (cap_task_alive) return false;   // уже идёт
    // Приложение камеры или видоискатель открыты: прекратить выдачу кадров
    // превью и дождаться воркера — cap_task работает с теми же fb и temp_buf.
    if (parent_ref) {
        preview_active = false;
        wait_preview_idle();
    }
    cap_task_alive = true;
    cap_kb = 0;
    cap_stage = 0;
    // 16 КБ стека — запас на AF + декод UXGA + JPEGENC с большим разбором
    if (xTaskCreatePinnedToCore(cap_task_fn, "cam_cap", 16384, nullptr,
                                2, nullptr, 1) != pdPASS) {
        cap_task_alive = false;
        cap_stage = -1;
        Serial.println("cap: task create failed");
        return false;
    }
    return true;
}

int camera_app_capture_poll(unsigned* kb) {
    if (kb) *kb = cap_kb;
    return cap_stage;
}

// Гасим «тёплую» камеру после 60 с простоя. Вызывается из loop() — тот же
// поток, что LVGL (снимок/закрытие приложения из LVGL не пересекаются),
// а капча-задача на ядре 1 выставляет cam_warm_until ДО снятия
// cap_task_alive, поэтому при живой задаче мы просто выходим.
void camera_app_warm_poll() {
    if (!cam_warm_until || parent_ref || cap_task_alive) return;
    if ((int32_t)(millis() - cam_warm_until) < 0) return;
    cam_warm_until = 0;
    camera_deinit();
    Serial.println("cam: warm timeout, deinit");
}

void camera_app_open(lv_obj_t* parent) {
    if (parent_ref) return;   // уже открыта (в т.ч. видоискатель чата «ИИ»)

    // Фоновый снимок из чата «ИИ» ещё идёт — двойной camera_init = паника.
    // Редкий случай: подождать окончания (снимок ≤ ~15 с).
    uint32_t t0 = millis();
    while (cap_task_alive && millis() - t0 < 15000) delay(10);
    if (cap_task_alive) {
        Serial.println("cam open: capture still running, abort");
        return;
    }

    parent_ref = parent;
    preview_active = false;
    saving = false;
    cam_brightness = 0;
    preview_fill = true;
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

    // Буфер превью и метрики AF: 1/4 UXGA = 400x300 (чётко для текста)
    temp_buf = (uint8_t*)ps_malloc(AF_W * AF_H * 2);
    if (!temp_buf) {
        lv_label_set_text_fmt(lbl_status, "%s %s",
                              LV_SYMBOL_WARNING, "No PSRAM");
        return;
    }

    preview_active = true;

    // Фокус при открытии: быстрая проверка (~0.2–0.7 с), полный перебор
    // только если фокус уехал; статус виден сразу
    lv_label_set_text_fmt(lbl_status, "%s %s",
                          LV_SYMBOL_REFRESH, lang_str_camera_focusing());
    lv_refr_now(lv_display_get_default());
    cam_focus = ensure_focus();

    lv_label_set_text_fmt(lbl_status, "%s %s  |  B:%d F:%d",
                          LV_SYMBOL_IMAGE, lang_str_camera_ready(),
                          cam_brightness, cam_focus);

    // Воркер декода превью на втором ядре — LVGL не блокируется
    pv_stop = false;
    xTaskCreatePinnedToCore(pv_task_fn, "cam_prev", 8192, nullptr, 1, &pv_task, 0);

    // 100ms timer — предпросмотр; декод идёт в воркере, UI не тормозит
    refresh_timer = lv_timer_create(refresh_cb, 100, nullptr);
}

// Общая остановка превью: таймер, воркер, буферы. Камеру НЕ гасим сразу —
// 60 с «тёплой» (camera_app_warm_poll из loop()).
static void preview_teardown() {
    if (refresh_timer) {
        lv_timer_del(refresh_timer);
        refresh_timer = nullptr;
    }

    // Остановить воркер превью и дождаться его выхода (fb и temp_buf
    // принадлежат ему, деинициализация камеры — только после остановки)
    pv_stop = true;
    if (pv_task) {
        xTaskNotifyGive(pv_task);
        uint32_t t0 = millis();
        while (pv_task && millis() - t0 < 1500) {
            delay(10);
        }
    }
    pv_stop = false;

    if (camera_is_ready()) cam_warm_until = millis() + 60000;

    if (canvas_buf) { free(canvas_buf); canvas_buf = nullptr; }
    if (work_buf) { free(work_buf); work_buf = nullptr; }
    if (temp_buf) { free(temp_buf); temp_buf = nullptr; }

    parent_ref = nullptr;
    lbl_status = nullptr;
    canvas = nullptr;
    preview_active = false;
    saving = false;
}

void camera_app_close() {
    preview_teardown();
    toast = nullptr;
    toast_lbl = nullptr;
}

// --- Съёмка в фоне (cap_task) с опросом этапов из LVGL ---
// Приложение камеры раньше снимало В ПОТОКЕ LVGL: ensure_focus (0.7–2.6 с)
// + save_photo (полный декод UXGA + транспонирование + перекодирование Q_BEST,
// несколько секунд) замораживали интерфейс. Теперь съёмку делает cap_task на
// ядре 1, а LVGL раз в тик опрашивает cap_stage и рисует плашки/статус.

static int last_cap_stage = -1;

static void toast_hide_delayed(uint32_t delay_ms) {
    lv_timer_t* t = lv_timer_create([](lv_timer_t* timer) {
        lv_timer_del(timer);
        toast_hide();
    }, delay_ms, nullptr);
    (void)t;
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
            if (cap_err_reason[0]) {   // запасной путь: фото сырое (повёрнуто)
                snprintf(t, sizeof(t), "Снято (%u KB)\n%s",
                         kb, cap_err_reason);
            } else {
                snprintf(t, sizeof(t), "%s (%u KB)",
                         lang_str_camera_captured(), kb);
            }
            toast_set(t, lv_color_hex(0x1B7F3B));
            if (lbl_status) lv_label_set_text_fmt(lbl_status, "%s OK! (%u KB)",
                                LV_SYMBOL_OK, kb);
            finish_capture();
            break;
        }
        case 5:
            toast_set(lang_str_camera_error(), lv_color_hex(0xB33A3A));
            if (lbl_status)
                lv_label_set_text_fmt(lbl_status, "%s %s",
                    LV_SYMBOL_WARNING,
                    cap_err_reason[0] ? cap_err_reason
                                      : lang_str_camera_error());
            finish_capture();
            break;
        default:   // 0 = инициализация
            break;
    }
}

// Вернуть предпросмотр и убрать плашку через delay_ms
static void schedule_resume(uint32_t delay_ms) {
    lv_timer_t* t = lv_timer_create([](lv_timer_t* timer) {
        lv_timer_del(timer);
        toast_hide();
        preview_active = true;
        saving = false;
        if (lbl_status) {
            lv_label_set_text_fmt(lbl_status, "%s %s  |  B:%d F:%d",
                                  LV_SYMBOL_IMAGE, lang_str_camera_ready(),
                                  cam_brightness, cam_focus);
        }
    }, delay_ms, nullptr);
    (void)t;
}

void camera_app_button(int button_id, int event) {
    // Долгое нажатие любой кнопки навигации (OK-long перехватывает main —
    // выход из приложения): переключение режима превью
    // «во всю ширину» (кроп сверху/снизу) ⇄ «весь кадр» (поля по бокам).
    if (event == BTN_EVENT_LONG_PRESSED) {
        if (button_id == BTN_ID_OK) return;
        if (saving) return;
        preview_fill = !preview_fill;
        toast_set(preview_fill ? lang_str_camera_mode_fill()
                               : lang_str_camera_mode_fit(),
                  lv_color_hex(0x3A3A3A));
        schedule_resume(1500);
        return;
    }

    if (event != BTN_EVENT_CLICKED) return;

    if (saving) return;   // во время съёмки управление недоступно

    if (button_id == BTN_ID_OK) {
        // Запустить съёмку в ФОНЕ (cap_task на ядре 1) — UI не замирает.
        // Этапы обновляются в refresh_cb → cap_poll.
        last_cap_stage = -1;
        toast_set(lang_str_camera_shooting(), lv_color_hex(0x2C6FBF));
        lv_refr_now(lv_display_get_default());
        saving = true;
        if (!camera_app_capture_start()) {
            saving = false;
            preview_active = true;
            toast_set(lang_str_camera_error(), lv_color_hex(0xB33A3A));
            schedule_resume(1500);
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
                                      cam_brightness, cam_focus);
        }
    } else if (button_id == BTN_ID_DOWN) {
        // Яркость -
        if (cam_brightness > -2) {
            cam_brightness--;
            camera_set_brightness(cam_brightness);
            if (lbl_status)
                lv_label_set_text_fmt(lbl_status, "B:%d F:%d",
                                      cam_brightness, cam_focus);
        }
    } else if (button_id == BTN_ID_RIGHT) {
        // Фокус — ближе (increase value)
        if (cam_focus < 1023) {
            cam_focus += 64;
            if (cam_focus > 1023) cam_focus = 1023;
            camera_set_focus(cam_focus);
            lv_label_set_text_fmt(lbl_status, "B:%d F:%d",
                                  cam_brightness, cam_focus);
        }
    } else if (button_id == BTN_ID_LEFT) {
        // Фокус — дальше (decrease value)
        if (cam_focus > 0) {
            cam_focus -= 64;
            if (cam_focus < 0) cam_focus = 0;
            camera_set_focus(cam_focus);
            lv_label_set_text_fmt(lbl_status, "B:%d F:%d",
                                  cam_brightness, cam_focus);
        }
    }
}

// --- Видоискатель для чата «ИИ» ---
// Живое превью во весь экран поверх чата (без шапки/кнопок камеры):
// пользователь видит кадр ДО съёмки, кадр делает cap_task по «OK».
// AF на открытии НЕ гоняем — кадр появляется мгновенно, точный перебор
// выполнит ensure_focus внутри cap_task.

static void vf_cleanup_partial() {
    if (refresh_timer) { lv_timer_del(refresh_timer); refresh_timer = nullptr; }
    if (canvas) { lv_obj_delete(canvas); canvas = nullptr; }
    if (canvas_buf) { free(canvas_buf); canvas_buf = nullptr; }
    if (work_buf) { free(work_buf); work_buf = nullptr; }
    if (temp_buf) { free(temp_buf); temp_buf = nullptr; }
    if (camera_is_ready()) cam_warm_until = millis() + 60000;
    parent_ref = nullptr;
    preview_active = false;
    vf_mode = false;
}

bool camera_viewfinder_open(lv_obj_t* parent) {
    if (!parent) return false;

    // Фоновый снимок ещё идёт — подождать (двойной camera_init = паника)
    uint32_t t0 = millis();
    while (cap_task_alive && millis() - t0 < 15000) delay(10);
    if (cap_task_alive || parent_ref) return false;   // снимок не кончился / камера занята

    parent_ref = parent;
    vf_mode = true;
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
        vf_cleanup_partial();
        return false;
    }
    memset(canvas_buf, 0, canvas_size);
    memset(work_buf, 0, canvas_size);

    canvas = lv_canvas_create(parent);
    lv_canvas_set_buffer(canvas, canvas_buf, IMG_W, IMG_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_align(canvas, LV_ALIGN_TOP_MID, 0, 0);

    if (!camera_init()) {
        vf_cleanup_partial();
        return false;
    }

    temp_buf = (uint8_t*)ps_malloc(AF_W * AF_H * 2);
    if (!temp_buf) {
        vf_cleanup_partial();
        return false;
    }

    preview_active = true;
    pv_stop = false;
    xTaskCreatePinnedToCore(pv_task_fn, "cam_prev", 8192, nullptr, 1, &pv_task, 0);
    refresh_timer = lv_timer_create(refresh_cb, 100, nullptr);
    return true;
}

void camera_viewfinder_close() {
    if (!vf_mode) return;
    // Снимок ещё идёт — fb/temp_buf принадлежат cap_task: дождаться,
    // иначе preview_teardown освободит буферы под ним (паника)
    uint32_t t0 = millis();
    while (cap_task_alive && millis() - t0 < 15000) delay(10);
    preview_teardown();
    vf_mode = false;
}

void camera_viewfinder_resume() {
    // После снимка (cap_task закончил) снова показывать кадры
    if (vf_mode && !cap_task_alive) preview_active = true;
}

bool camera_viewfinder_active() {
    return vf_mode;
}
