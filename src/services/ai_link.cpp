#include "services/ai_link.h"
#include "services/lang_service.h"
#include "services/time_service.h"
#include "services/storage_service.h"
#include "services/wifi_service.h"
#include "ui/ui_manager.h"
#include "ui/app_host.h"
#include <Arduino.h>
#include <WebServer.h>
#include <lvgl.h>
#include <FS.h>
#include <LittleFS.h>
#include <SD_MMC.h>
#include <freertos/semphr.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>

// Данные общие: пишутся из LVGL-потока (событие фото) и HTTP-задачи
// (обмен от телефона), читаются из LVGL (экран «ИИ»).
// lk_mux — критическая секция; hist_file_sem — сериализация записи файла.
#define ANSWER_MAX 4096
#define HIST_FILE  "/ai_chat.log"

static portMUX_TYPE lk_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t hist_file_sem = nullptr;

static WebServer server(80);

static fs::FS*    photo_fs = nullptr;
static char       photo_path[64] = {0};
static char       photo_name[32] = {0};
static uint32_t   photo_id = 0;
static AiLinkState state = AI_LINK_IDLE;

static char       answer_buf[ANSWER_MAX];
static size_t     answer_len = 0;
static uint32_t   answer_seq = 0;
static uint32_t   ui_seq = 0;      // любое событие чата → автооткрытия экрана
static uint32_t boot_id = 0;
static uint32_t send_seq = 0;
static bool request_pending = false;
static AiPrompt request_prompt;
static fs::FS* request_photo_fs = nullptr;
static char request_photo_path[64] = {};

// Кольцо истории: без memmove, head — слот следующей записи
static AiHistEntry hist[AI_HIST_MAX];
static int         hist_head = 0;
static int         hist_cnt = 0;
static uint32_t    hist_seq = 0;

// Буферы под запись файла (защищены hist_file_sem)
static AiHistEntry pers_tmp;
static char        pers_line[AI_HIST_Q + AI_HIST_A + 64];

static volatile bool ai_ready = false;
static volatile bool server_started = false;

static size_t sanitize_utf8(char* s, size_t max);   // см. «Разбор», ниже

// ---------- Геттеры ----------

AiLinkState ai_link_state() {
    portENTER_CRITICAL(&lk_mux);
    AiLinkState s = state;
    portEXIT_CRITICAL(&lk_mux);
    return s;
}

uint32_t ai_link_photo_id() {
    portENTER_CRITICAL(&lk_mux);
    uint32_t id = photo_id;
    portEXIT_CRITICAL(&lk_mux);
    return id;
}

uint32_t ai_link_answer_seq() {
    return answer_seq;  // uint32 — атомарное чтение на Xtensa
}

uint32_t ai_link_history_seq() {
    return hist_seq;
}

bool ai_link_request_pending() {
    portENTER_CRITICAL(&lk_mux);
    const bool pending = request_pending;
    portEXIT_CRITICAL(&lk_mux);
    return pending;
}

static void queue_request(const AiPrompt& prompt, fs::FS* fs, const char* path) {
    // lk_mux is held by the caller. Keep the requested file even if a separate
    // photo is taken with the standalone camera while the phone is working.
    ++send_seq;
    if (send_seq == 0) ++send_seq;
    request_pending = true;
    request_prompt = prompt;
    request_photo_fs = fs;
    strncpy(request_photo_path, path ? path : "", sizeof(request_photo_path) - 1);
    request_photo_path[sizeof(request_photo_path) - 1] = '\0';
    state = fs ? AI_LINK_PENDING : AI_LINK_TAKEN;
}

bool ai_link_request_text(const AiPrompt& prompt) {
    if (!prompt.text[0]) return false;
    portENTER_CRITICAL(&lk_mux);
    const bool accepted = !request_pending;
    if (accepted) queue_request(prompt, nullptr, nullptr);
    portEXIT_CRITICAL(&lk_mux);
    return accepted;
}

int ai_link_history_count() {
    portENTER_CRITICAL(&lk_mux);
    int n = hist_cnt;
    portEXIT_CRITICAL(&lk_mux);
    return n;
}

bool ai_link_history_get(int idx, AiHistEntry* out) {
    if (!out || idx < 0) return false;
    bool ok = false;
    portENTER_CRITICAL(&lk_mux);
    if (idx < hist_cnt) {
        int phys = (hist_head - hist_cnt + idx + AI_HIST_MAX * 2) % AI_HIST_MAX;
        *out = hist[phys];
        ok = true;
    }
    portEXIT_CRITICAL(&lk_mux);
    return ok;
}

// ---------- История: кодирование строк файла ----------

// '\n' → "\\n", '\\' → "\\\", '\t'/0x1F → ' ', '\r' убрать
static void esc_write(char* dst, size_t max, size_t* pos, const char* src) {
    for (size_t i = 0; src[i] && *pos < max - 1; i++) {
        char c = src[i];
        if (c == '\r') continue;
        if (c == '\n' || c == '\\') {
            if (*pos >= max - 2) break;
            dst[(*pos)++] = '\\';
            dst[(*pos)++] = (c == '\n') ? 'n' : '\\';
        } else if (c == '\t' || c == '\x1f') {
            dst[(*pos)++] = ' ';
        } else {
            dst[(*pos)++] = c;
        }
    }
    dst[*pos] = '\0';
}

static void esc_read(const char* src, char* dst, size_t max) {
    size_t o = 0;
    for (size_t i = 0; src[i] && o < max - 1; i++) {
        char c = src[i];
        if (c == '\\' && src[i + 1]) {
            i++;
            c = (src[i] == 'n') ? '\n' : src[i];  // \n и \\, прочее — как есть
        }
        dst[o++] = c;
    }
    dst[o] = '\0';
}

// Обрезать ровно по границе UTF-8 (не рвать символ посередине)
static void utf8_cut(char* s, size_t max) {
    if (strlen(s) < max) return;
    s[max - 1] = '\0';
    size_t n = strlen(s);
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    s[n] = '\0';
}

// Файл: строки вида "T\x1fHH:MM\x1fq\x1fa\n" (экранировано)
static void persist_append(int phys) {
    if (!hist_file_sem) return;
    xSemaphoreTake(hist_file_sem, portMAX_DELAY);
    portENTER_CRITICAL(&lk_mux);
    pers_tmp = hist[phys];
    portEXIT_CRITICAL(&lk_mux);

    size_t pos = 0;
    pers_line[pos++] = (char)('0' + pers_tmp.type);
    pers_line[pos++] = '\x1f';
    esc_write(pers_line, sizeof(pers_line), &pos, pers_tmp.time);
    pers_line[pos++] = '\x1f';
    esc_write(pers_line, sizeof(pers_line), &pos, pers_tmp.q);
    pers_line[pos++] = '\x1f';
    esc_write(pers_line, sizeof(pers_line), &pos, pers_tmp.a);
    pers_line[pos++] = '\n';
    pers_line[pos] = '\0';

    File f;
    if (storage_flash_can_write(pos)) f = LittleFS.open(HIST_FILE, FILE_APPEND);
    if (f) {
        f.print(pers_line);
        f.close();
    }
    xSemaphoreGive(hist_file_sem);
}

// Добавить событие в чат (type: 0=фото, 1=вопрос+ответ)
static void hist_add(uint8_t type, const char* q, const char* a) {
    // Время считаем ДО критической секции: localtime() берёт newlib-замок,
    // а внутри portENTER_CRITICAL (прерывания замаскированы) newlib считает
    // себя в прерывании и abort() — «recursive mutex in ISR context»
    // (бэкстрейс: locks.c:139 ← _tzset ← localtime ← hist_add).
    char stamp[12];
    time_hm(stamp, sizeof(stamp));

    portENTER_CRITICAL(&lk_mux);
    AiHistEntry& e = hist[hist_head];
    memset(&e, 0, sizeof(e));
    e.type = type;
    strncpy(e.time, stamp, sizeof(e.time) - 1);
    strncpy(e.q, q ? q : "", AI_HIST_Q - 1);
    strncpy(e.a, a ? a : "", AI_HIST_A - 1);
    utf8_cut(e.q, AI_HIST_Q);
    utf8_cut(e.a, AI_HIST_A);
    hist_head = (hist_head + 1) % AI_HIST_MAX;
    if (hist_cnt < AI_HIST_MAX) hist_cnt++;
    hist_seq++;
    if (type == 1) {           // полный обмен — автооткрытие + «ответ получен»
        answer_seq++;
        state = AI_LINK_ANSWERED;
        ui_seq++;
    } else if (type == 2) {     // вопрос с телефона — тоже показать чат
        ui_seq++;
    }
    int phys = (hist_head - 1 + AI_HIST_MAX) % AI_HIST_MAX;
    portEXIT_CRITICAL(&lk_mux);

    persist_append(phys);
}

// Переписать файл истории актуальными строками (компактизация / дозапись)
static void persist_rewrite() {
    if (!hist_file_sem) return;
    xSemaphoreTake(hist_file_sem, portMAX_DELAY);
    File w;
    if (storage_flash_can_write(sizeof(pers_line) * AI_HIST_MAX)) {
        w = LittleFS.open(HIST_FILE, FILE_WRITE);
    }
    if (w) {
        for (int i = 0; i < hist_cnt; i++) {
            int phys = (hist_head - hist_cnt + i + AI_HIST_MAX * 2) % AI_HIST_MAX;
            AiHistEntry e;
            portENTER_CRITICAL(&lk_mux);
            e = hist[phys];
            portEXIT_CRITICAL(&lk_mux);
            size_t pos = 0;
            pers_line[pos++] = (char)('0' + e.type);
            pers_line[pos++] = '\x1f';
            esc_write(pers_line, sizeof(pers_line), &pos, e.time);
            pers_line[pos++] = '\x1f';
            esc_write(pers_line, sizeof(pers_line), &pos, e.q);
            pers_line[pos++] = '\x1f';
            esc_write(pers_line, sizeof(pers_line), &pos, e.a);
            pers_line[pos++] = '\n';
            pers_line[pos] = '\0';
            w.print(pers_line);
        }
        w.close();
    }
    xSemaphoreGive(hist_file_sem);
}

// Ответ пришёл на последний «висящий» вопрос (type=2) — дописать его туда.
// false = висящего вопроса нет, вызывающий должен дописать новый обмен.
static bool hist_fill_last_answer(const char* a) {
    bool filled = false;
    portENTER_CRITICAL(&lk_mux);
    if (hist_cnt > 0) {
        int phys = (hist_head - 1 + AI_HIST_MAX) % AI_HIST_MAX;
        if (hist[phys].type == 2) {
            strncpy(hist[phys].a, a ? a : "", AI_HIST_A - 1);
            utf8_cut(hist[phys].a, AI_HIST_A);
            hist[phys].type = 1;
            hist_seq++;
            ui_seq++;
            answer_seq++;
            state = AI_LINK_ANSWERED;
            filled = true;
        }
    }
    portEXIT_CRITICAL(&lk_mux);

    if (filled) persist_rewrite();   // строка в файле уже лежит — переписать
    return filled;
}

// Загрузка истории из файла + компактизация (файл ≤ AI_HIST_MAX строк)
static void hist_load() {
    if (!LittleFS.exists(HIST_FILE)) return;
    File f = LittleFS.open(HIST_FILE, FILE_READ);
    if (!f) return;
    size_t sz = f.size();
    constexpr size_t read_limit = 64 * 1024;
    const bool tail_only = sz > read_limit;
    if (tail_only) {
        if (!f.seek(sz - read_limit)) return;
        sz = read_limit;
    }
    char* buf = (char*)malloc(sz + 1);
    if (!buf) { f.close(); return; }
    const size_t got = f.read((uint8_t*)buf, sz);
    buf[got] = '\0';
    f.close();

    char* start = tail_only ? strchr(buf, '\n') : buf;
    char* line = start ? strtok(start + (tail_only ? 1 : 0), "\n") : nullptr;
    while (line) {
        // Формат: "T\x1fHH:MM\x1fq\x1fa" — разделители после типа,
        // времени и вопроса; ответ идёт до конца строки.
        if (strlen(line) > 4 && line[1] == '\x1f') {
            uint8_t type = (uint8_t)(line[0] - '0');
            char* f1 = strchr(line + 2, '\x1f');               // конец time
            char* f2 = f1 ? strchr(f1 + 1, '\x1f') : nullptr;  // конец q
            if (type <= 2 && f1 && f2) {
                *f1 = '\0';
                *f2 = '\0';
                AiHistEntry& e = hist[hist_head];
                memset(&e, 0, sizeof(e));
                e.type = type;
                strncpy(e.time, line + 2, sizeof(e.time) - 1);
                esc_read(f1 + 1, e.q, AI_HIST_Q);
                esc_read(f2 + 1, e.a, AI_HIST_A);
                // Старые записи могли прийти до санитайза — почистить
                sanitize_utf8(e.q, AI_HIST_Q);
                sanitize_utf8(e.a, AI_HIST_A);
                hist_head = (hist_head + 1) % AI_HIST_MAX;
                if (hist_cnt < AI_HIST_MAX) hist_cnt++;
            }
        }
        line = strtok(nullptr, "\n");
    }
    free(buf);

    persist_rewrite();            // компактизация: только актуальные строки
    if (hist_cnt) hist_seq = 1;   // есть прошлая переписка (не открывать экран)
    Serial.printf("ai_link: history loaded (%d entries)\n", hist_cnt);
}

// ---------- Очередь фото ----------

void ai_link_notify_photo(fs::FS* f, const char* path, const AiPrompt* prompt) {
    if (!f || !path) return;
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;

    portENTER_CRITICAL(&lk_mux);
    photo_fs = f;
    strncpy(photo_path, path, sizeof(photo_path) - 1);
    photo_path[sizeof(photo_path) - 1] = '\0';
    strncpy(photo_name, base, sizeof(photo_name) - 1);
    photo_name[sizeof(photo_name) - 1] = '\0';
    photo_id++;
    const bool queued = prompt && !request_pending;
    if (queued) queue_request(*prompt, f, path);
    else if (!request_pending) state = AI_LINK_PENDING;
    portEXIT_CRITICAL(&lk_mux);

    if (!queued) hist_add(0, "", "");
    Serial.printf("ai_link: photo #%u queued (%s)\n",
                  (unsigned)photo_id, photo_path);
}

// ---------- Разбор ----------

static void url_decode(const char* in, char* out, size_t max) {
    size_t o = 0;
    auto hex = [](char h) -> int {
        if (h >= '0' && h <= '9') return h - '0';
        if (h >= 'a' && h <= 'f') return h - 'a' + 10;
        if (h >= 'A' && h <= 'F') return h - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; in[i] && o < max - 1; i++) {
        char c = in[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && in[i + 1] && in[i + 2]) {
            int hi = hex(in[i + 1]), lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                c = (char)(hi * 16 + lo);
                i += 2;
            }
        }
        out[o++] = c;
    }
    out[o] = '\0';
}

static void json_escape_write(String& out, const char* s) {
    for (size_t i = 0; s[i]; i++) {
        char c = s[i];
        if (c == '"')       out += F("\\\"");
        else if (c == '\\') out += F("\\\\");
        else if (c == '\n') out += F("\\n");
        else if (c == '\r') out += F("\\r");
        else if (c == '\t') out += F("\\t");
        else if ((unsigned char)c < 0x20) { /* пропускаем управляющие */ }
        else out += c;
    }
}

// ---------- Санитайз текста от ИИ/телефона ----------
// Шрифт lv_font_cyr_14 покрывает не всё (см. scripts/gen_fonts.sh): эмодзи,
// китайский, маталнум-символы в нём отсутствуют — LVGL рисует их пустым
// квадратом. Порядок обработки кодпоинта:
//   1) есть глиф в шрифте — оставляем как есть;
//   2) fullwidth ASCII (U+FF01..FF5E) — сводим к обычному ASCII;
//   3) известные символы — заменяем ASCII-текстом;
//   4) остальное — молча убираем (эмодзи, ZWJ-последовательности и т.п.).
// Таблица замен обязана быть не длиннее исходной UTF-8-последовательности —
// санитайз работает на месте.
static const char* sanitize_repl(uint32_t cp) {
    switch (cp) {
        case 0x2194: return "<->";      // ↔
        case 0x21D0: return "<=";       // ⇐
        case 0x21D2: return "=>";       // ⇒
        case 0x21D4: return "<=>";      // ⇔
        case 0x2103: return "\xC2\xB0" "C";   // °C
        case 0x2109: return "\xC2\xB0" "F";   // °F
        case 0x2122: return "TM";       // ™
        case 0x2215: return "/";        // ∕
        case 0x2044: return "/";        // ⁄
        case 0x25A0: return "#";        // ■
        case 0xFFFD: return "?";        // �
        default: return nullptr;
    }
}

static size_t sanitize_utf8(char* s, size_t max) {
    size_t i = 0, o = 0, removed = 0;
    while (s[i] && o < max - 1) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp;
        int n;
        if (c < 0x80)               { cp = c;                n = 1; }
        else if ((c & 0xE0) == 0xC0){ cp = c & 0x1F;         n = 2; }
        else if ((c & 0xF0) == 0xE0){ cp = c & 0x0F;         n = 3; }
        else if ((c & 0xF8) == 0xF0){ cp = c & 0x07;         n = 4; }
        else { i++; removed++; continue; }            // битый байт
        for (int k = 1; k < n; k++) {
            if ((s[i + k] & 0xC0) != 0x80) { n = 0; break; }
            cp = (cp << 6) | ((uint8_t)s[i + k] & 0x3F);
        }
        if (!n) { i++; removed++; continue; }         // битая последовательность
        i += n;

        if (cp == '\n' || cp == '\r' || cp == '\t') { s[o++] = (char)cp; continue; }
        if (cp < 0x20 || cp == 0x7F) { removed++; continue; }

        lv_font_glyph_dsc_t d;
        if (lv_font_get_glyph_dsc(&lv_font_cyr_14, &d, cp, 0)) {
            for (int k = 0; k < n; k++) s[o++] = s[i - n + k];
            continue;
        }
        if (cp >= 0xFF01 && cp <= 0xFF5E) {           // fullwidth → ASCII
            s[o++] = (char)(cp - 0xFEE0);
            continue;
        }
        const char* r = sanitize_repl(cp);
        if (r) {
            while (*r && o < max - 1) s[o++] = *r++;
        } else {
            removed++;                                // убрали (эмодзи и пр.)
        }
    }
    s[o] = '\0';
    return removed;
}

// ---------- HTTP-обработчики (HTTP-задача) ----------

// Время с телефона (заголовки X-Time/X-Tz) — см. services/time_service.
// NTP недоступен (ESP не в интернете), поэтому часы заводим от телефона.
static void time_from_headers() {
    String th = server.header("X-Time");
    if (th.length())
        time_service_set_utc(strtoll(th.c_str(), nullptr, 10));
    String tz = server.header("X-Tz");
    if (tz.length())
        time_service_set_tz((int32_t)strtol(tz.c_str(), nullptr, 10));
}

static uint32_t parse_request(const String& token) {
    char* end = nullptr;
    const unsigned long boot = strtoul(token.c_str(), &end, 10);
    if (!end || *end != ':' || boot != boot_id) return 0;
    const unsigned long seq = strtoul(end + 1, &end, 10);
    return end && *end == '\0' ? (uint32_t)seq : 0;
}

static void h_state() {
    time_from_headers();
    char name[32];
    AiPrompt prompt;
    portENTER_CRITICAL(&lk_mux);
    memcpy(name, photo_name, sizeof(name));
    const AiLinkState st = state;
    const uint32_t id = photo_id;
    const uint32_t send = send_seq;
    const uint32_t seq = answer_seq;
    const size_t alen = answer_len;
    const uint32_t hseq = hist_seq;
    const int count = hist_cnt;
    const bool pending = request_pending;
    const bool with_photo = request_photo_fs != nullptr;
    if (pending) prompt = request_prompt;
    portEXIT_CRITICAL(&lk_mux);

    char fields[256];
    snprintf(fields, sizeof(fields),
             "{\"state\":%d,\"id\":%u,\"seq\":%u,\"alen\":%u,\"hseq\":%u,\"hcnt\":%d,\"send\":0,\"boot\":%u,\"name\":\"",
             (int)st, (unsigned)id, (unsigned)seq, (unsigned)alen, (unsigned)hseq,
             count, (unsigned)boot_id);
    String out(fields);
    json_escape_write(out, name);
    out += '\"';
    if (send != 0) {
        out += F(",\"request\":{\"seq\":");
        out += (unsigned)send;
        out += F(",\"pending\":");
        out += pending ? "true" : "false";
        if (pending) {
            out += F(",\"photo\":");
            out += with_photo ? "true" : "false";
            out += F(",\"length\":");
            out += (unsigned)prompt.length;
            out += F(",\"text\":\"");
            json_escape_write(out, prompt.text);
            out += '\"';
        }
        out += '}';
    }
    out += '}';
    server.send(200, "application/json", out);
}

static void h_photo() {
    const String token = server.arg("request");
    const uint32_t requested = parse_request(token);
    fs::FS* fsp = nullptr;
    char p[64] = {};
    portENTER_CRITICAL(&lk_mux);
    if (token.isEmpty()) {
        fsp = photo_fs;
        memcpy(p, photo_path, sizeof(p));
    } else if (request_pending && requested != 0 && requested == send_seq) {
        fsp = request_photo_fs;
        memcpy(p, request_photo_path, sizeof(p));
    }
    portEXIT_CRITICAL(&lk_mux);

    if (!fsp || !p[0]) {
        server.send(404, "application/json", "{\"err\":\"no photo\"}");
        return;
    }
    File f = fsp->open(p, FILE_READ);
    if (!f) {
        server.send(404, "application/json", "{\"err\":\"open failed\"}");
        return;
    }
    server.streamFile(f, "image/jpeg");
    f.close();

    portENTER_CRITICAL(&lk_mux);
    if (state == AI_LINK_PENDING && (!token.isEmpty() || !request_pending)) state = AI_LINK_TAKEN;
    portEXIT_CRITICAL(&lk_mux);
    Serial.printf("ai_link: photo %s sent to phone\n", p);
}

// Общий обработчик ответа: вопрос (опц., URL-encoded в заголовке) + текст
static void handle_chat_reply() {
    time_from_headers();
    String id_h = server.header("X-Id");
    String q_h = server.header("X-Question");
    String token = server.header("X-Request-Id");
    String body = server.arg("plain");
    if (body.length() == 0) {
        server.send(400, "text/plain", "empty body");
        return;
    }
    if (!token.isEmpty()) {
        const uint32_t requested = parse_request(token);
        portENTER_CRITICAL(&lk_mux);
        const bool matches = requested != 0 && requested == send_seq;
        const bool pending = request_pending;
        portEXIT_CRITICAL(&lk_mux);
        if (!matches || !pending) {
            server.send(matches ? 200 : 409, "text/plain", matches ? "ok" : "request changed");
            return;
        }
    }
    if ((size_t)body.length() >= ANSWER_MAX)
        body = body.substring(0, ANSWER_MAX - 1);

    char qdec[AI_HIST_Q];
    url_decode(q_h.c_str(), qdec, sizeof(qdec));
    size_t q_rm = sanitize_utf8(qdec, sizeof(qdec));

    // Ответ тоже чистим: квадраты в шрифте вместо чужих символов
    static char txt[ANSWER_MAX];   // HTTP-задача однопоточная — буфер общий
    size_t blen = body.length();
    if (blen >= ANSWER_MAX) blen = ANSWER_MAX - 1;
    memcpy(txt, body.c_str(), blen);
    txt[blen] = '\0';
    size_t a_rm = sanitize_utf8(txt, sizeof(txt));
    size_t tlen = strlen(txt);

    portENTER_CRITICAL(&lk_mux);
    memcpy(answer_buf, txt, tlen);
    answer_len = tlen;
    portEXIT_CRITICAL(&lk_mux);

    if (!token.isEmpty()) {
        portENTER_CRITICAL(&lk_mux);
        memcpy(qdec, request_prompt.text, sizeof(qdec));
        request_pending = false;
        portEXIT_CRITICAL(&lk_mux);
        hist_add(1, qdec, txt);
    } else if (!hist_fill_last_answer(txt)) {
        hist_add(1, qdec, txt);
    }

    Serial.printf("ai_link: chat reply #%u (X-Id=%s, q=%u chars, a=%u chars)\n",
                  (unsigned)answer_seq, id_h.c_str(),
                  (unsigned)strlen(qdec), (unsigned)tlen);
    if (q_rm + a_rm)
        Serial.printf("ai_link: sanitize: removed %u unsupported chars\n",
                      (unsigned)(q_rm + a_rm));
    server.send(200, "text/plain", "ok");
}

// POST /api/chat — вопрос+ответ (новый контракт приложения)
static void h_chat() { handle_chat_reply(); }

// POST /api/answer — только ответ (обратная совместимость)
static void h_answer() { handle_chat_reply(); }

// POST /api/question — вопрос с телефона без ответа (type=2, рисуется «…»,
// пока ИИ не ответит через /api/chat или /api/answer)
static void h_question() {
    time_from_headers();
    String q_h = server.header("X-Question");
    char qdec[AI_HIST_Q];
    url_decode(q_h.c_str(), qdec, sizeof(qdec));
    size_t q_rm = sanitize_utf8(qdec, sizeof(qdec));
    if (!qdec[0]) {
        server.send(400, "text/plain", "no question");
        return;
    }
    hist_add(2, qdec, "");
    Serial.printf("ai_link: question from phone (%u chars%s%u)\n",
                  (unsigned)strlen(qdec),
                  q_rm ? ", cleaned=" : "", (unsigned)q_rm);
    server.send(200, "text/plain", "ok");
}

// GET /api/history — вся переписка для телефона
static void h_history() {
    String out;
    out.reserve(2048 + hist_cnt * (AI_HIST_Q + AI_HIST_A));
    out += '[';
    for (int i = 0; i < hist_cnt; i++) {
        AiHistEntry e;
        if (!ai_link_history_get(i, &e)) continue;
        if (i) out += ',';
        out += F("{\"t\":");
        out += (int)e.type;
        out += F(",\"time\":\"");
        out += e.time;
        out += F("\",\"q\":\"");
        json_escape_write(out, e.q);
        out += F("\",\"a\":\"");
        json_escape_write(out, e.a);
        out += F("\"}");
    }
    out += ']';
    server.send(200, "application/json", out);
}

// ---------- Файловый API (телефон: список/скачать/загрузить/удалить) ----------
// Виртуальные пути: "/flash/..." → LittleFS, "/sd/..." → SD (/sdcard).
// "/" — корень с двумя папками (sd — только если карта вставлена).

static fs::FS* fs_resolve(const String& vpath, String& real) {
    int prefix;
    fs::FS* fsp;
    if (vpath == "/flash" || vpath.startsWith("/flash/")) {
        prefix = 6;
        fsp = &LittleFS;
    } else if (vpath == "/sd" || vpath.startsWith("/sd/")) {
        prefix = 3;
        fsp = &SD_MMC;
    } else {
        return nullptr;
    }

    // FS::open добавляет точку монтирования сам, в том числе для SD_MMC.
    real = vpath.substring(prefix);
    if (real.isEmpty()) real = "/";
    if (real.indexOf('\\') >= 0 || strlen(real.c_str()) != real.length()) return nullptr;
    for (int start = 1; start < (int)real.length();) {
        int end = real.indexOf('/', start);
        if (end < 0) end = real.length();
        String part = real.substring(start, end);
        if (part.isEmpty() || part == "." || part == "..") return nullptr;
        start = end + 1;
    }
    return fsp;
}

// GET /api/fs?path=/flash/images — список каталога
static void h_fs() {
    String vp = server.arg("path");
    if (!vp.length()) vp = "/";

    if (vp == "/") {
        String out = F("[{\"n\":\"flash\",\"d\":1}");
        if (SD_MMC.cardType() != CARD_NONE) out += F(",{\"n\":\"sd\",\"d\":1}");
        out += ']';
        server.send(200, "application/json", out);
        return;
    }

    String real;
    fs::FS* fsp = fs_resolve(vp, real);
    if (!fsp) { server.send(400, "application/json", "{\"err\":\"bad path\"}"); return; }

    File dir = fsp->open(real, FILE_READ);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        server.send(404, "application/json", "{\"err\":\"not found\"}");
        return;
    }

    String out;
    out.reserve(2048);
    out += '[';
    bool first = true;
    File e;
    while ((e = dir.openNextFile())) {
        String n = e.name();
        int sl = n.lastIndexOf('/');
        if (sl >= 0) n = n.substring(sl + 1);
        if (n.length()) {
            if (!first) out += ',';
            first = false;
            out += F("{\"n\":\"");
            json_escape_write(out, n.c_str());
            out += F("\",\"s\":");
            out += (unsigned long)e.size();
            out += F(",\"d\":");
            out += e.isDirectory() ? 1 : 0;
            out += '}';
        }
        e.close();
    }
    out += ']';
    dir.close();
    server.send(200, "application/json", out);
}

// GET /api/file?path=/flash/img.jpg — скачать файл
static void h_file_get() {
    String vp = server.arg("path");
    String real;
    fs::FS* fsp = fs_resolve(vp, real);
    if (!fsp) { server.send(400, "text/plain", "bad path"); return; }
    File f = fsp->open(real, FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        server.send(404, "text/plain", "not found");
        return;
    }
    server.streamFile(f, "application/octet-stream");
    f.close();
}

// POST /api/file?path=/flash/new.bin — загрузить (потоково, по 2-4 КБ)
static fs::FS* up_fs = nullptr;
static String up_real;
static String up_temp;
static File up_file;
static bool up_complete = false;
static int up_status = 0;

static String upload_side_path(const char* suffix) {
    String path;
    do {
        path = "/.camlink-" + String(esp_random(), HEX) + suffix;
    } while (up_fs->exists(path));
    return path;
}

static void reset_upload() {
    up_file.close();
    if (up_fs && !up_temp.isEmpty()) up_fs->remove(up_temp);
    up_fs = nullptr;
    up_real = "";
    up_temp = "";
    up_complete = false;
    up_status = 0;
}

static void h_file_upload() {
    HTTPUpload& u = server.upload();
    switch (u.status) {
        case UPLOAD_FILE_START: {
            if (up_status != 0) {
                up_status = 400;
                return;
            }
            up_status = 400;
            up_fs = fs_resolve(server.arg("path"), up_real);
            if (!up_fs || up_real == "/" || up_real.endsWith("/") || u.name != "file") return;

            File existing = up_fs->open(up_real, FILE_READ);
            if (existing && existing.isDirectory()) return;
            existing.close();

            String directory = up_real.substring(0, up_real.lastIndexOf('/'));
            if (directory.isEmpty()) directory = "/";
            File parent = up_fs->open(directory, FILE_READ);
            if (!parent || !parent.isDirectory()) {
                up_status = 404;
                return;
            }
            parent.close();

            const int content_length = server.clientContentLength();
            if (up_fs == &LittleFS && (content_length <= 0 ||
                !storage_flash_can_write((size_t)content_length))) {
                up_status = 507;
                return;
            }

            up_temp = upload_side_path(".tmp");
            up_file = up_fs->open(up_temp, FILE_WRITE);
            up_status = up_file ? 200 : 500;
            break;
        }
        case UPLOAD_FILE_WRITE:
            if (up_status == 200 && up_file.write(u.buf, u.currentSize) != u.currentSize) {
                up_status = 500;
            }
            break;
        case UPLOAD_FILE_END: {
            up_file.close();
            if (up_status != 200) break;
            File written = up_fs->open(up_temp, FILE_READ);
            up_complete = written && written.size() == u.totalSize;
            if (!up_complete) up_status = 500;
            break;
        }
        case UPLOAD_FILE_ABORTED:
            reset_upload();
            break;
    }
}

static bool commit_upload() {
    if (up_fs->rename(up_temp, up_real)) return true;
    if (!up_fs->exists(up_real)) return false;

    // FAT может не заменять файл при rename. Держим прежнюю версию до коммита.
    String backup = upload_side_path(".bak");
    if (!up_fs->rename(up_real, backup)) return false;
    if (!up_fs->rename(up_temp, up_real)) {
        if (!up_fs->rename(backup, up_real)) {
            Serial.printf("File upload recovery: %s retained at %s\n",
                          up_real.c_str(), backup.c_str());
        }
        return false;
    }
    up_fs->remove(backup);
    return true;
}

static void h_file_post() {
    int status = up_status ? up_status : 400;
    if (status == 200 && (!up_complete || !commit_upload())) status = 500;
    reset_upload();
    if (status == 200) server.send(200, "application/json", "{\"ok\":1}");
    else if (status == 404) server.send(404, "application/json", "{\"err\":\"parent not found\"}");
    else if (status == 400) server.send(400, "application/json", "{\"err\":\"expected multipart file and valid path\"}");
    else if (status == 507) server.send(507, "application/json", "{\"err\":\"not enough flash space\"}");
    else server.send(500, "application/json", "{\"err\":\"write failed\"}");
}

// DELETE /api/file?path=/flash/img.jpg — удалить файл или пустую папку
static void h_file_del() {
    String vp = server.arg("path");
    String real;
    fs::FS* fsp = fs_resolve(vp, real);
    if (!fsp || real == "/") {
        server.send(400, "application/json", "{\"err\":\"bad path\"}");
        return;
    }
    if (!fsp->exists(real)) {
        server.send(404, "application/json", "{\"err\":\"not found\"}");
        return;
    }
    File entry = fsp->open(real, FILE_READ);
    const bool dir = entry && entry.isDirectory();
    entry.close();
    if (!(dir ? fsp->rmdir(real) : fsp->remove(real))) {
        server.send(500, "application/json", "{\"err\":\"remove failed\"}");
        return;
    }
    server.send(200, "application/json", "{\"ok\":1}");
}

// Страница для отладки из браузера телефона
static void h_root() {
    char name[32];
    char ans[ANSWER_MAX];
    AiLinkState st;
    uint32_t id;
    size_t alen;

    portENTER_CRITICAL(&lk_mux);
    strncpy(name, photo_name, sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    st = state;
    id = photo_id;
    alen = answer_len;
    memcpy(ans, answer_buf, answer_len);
    ans[answer_len] = '\0';
    portEXIT_CRITICAL(&lk_mux);

    String html;
    html.reserve(1024 + alen);
    html += F("<html><head><meta charset='utf-8'>"
              "<meta name='viewport' content='width=device-width,initial-scale=1'>"
              "<title>CheatSheet2</title>"
              "<style>body{background:#0A1628;color:#eee;font-family:sans-serif;"
              "padding:16px}a{color:#4FA3FF}pre{white-space:pre-wrap;"
              "background:#132238;padding:12px;border-radius:8px}</style></head><body>");
    html += F("<h2>CheatSheet2</h2><p>state=");
    html += String((int)st);
    html += F(" photo_id=");
    html += String(id);
    if (name[0]) {
        html += F(" (");
        html += name;
        html += F(")");
    }
    html += F("</p>");
    if (st == AI_LINK_PENDING || st == AI_LINK_TAKEN)
        html += F("<p><a href='/api/photo'>&#8595; скачать фото</a></p>");
    html += F("<p><a href='/api/history'>переписка (JSON)</a></p>");
    if (alen) {
        html += F("<p>Последний ответ:</p><pre>");
        for (size_t i = 0; i < alen; i++) {
            char c = ans[i];
            if (c == '&') html += F("&amp;");
            else if (c == '<') html += F("&lt;");
            else if (c == '>') html += F("&gt;");
            else html += c;
        }
        html += F("</pre>");
    }
    html += F("</body></html>");
    server.send(200, "text/html", html);
}

// ---------- LVGL-таймер: автооткрытия экрана «ИИ» ----------

static void poll_cb(lv_timer_t*) {
    uint32_t seq = ui_seq;   // вопрос или ответ — открыть чат в любом случае
    if (seq == 0) return;
    static uint32_t seen_seq = 0;
    if (seq == seen_seq) return;

    if (ui_manager_current() == SCREEN_SPLASH) return;

    int ai_idx = app_host_ai_index();
    if (ai_idx < 0) return;

    if (app_host_in_app() && app_host_current() == ai_idx) {
        seen_seq = seq;
        return;
    }
    seen_seq = seq;
    app_host_open_index(ai_idx);
}

// ---------- Сервер ----------

static void http_task_fn(void*) {
    for (;;) {
        if (server_started) server.handleClient();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void ai_link_ensure_server() {
    if (server_started || !ai_ready) return;
    if (!wifi_service_running()) {
        Serial.println("ai_link: server deferred (WiFi off)");
        return;
    }
    server.begin();
    server_started = true;
    Serial.println("ai_link: HTTP server on :80");
}

void ai_link_init() {
    hist_file_sem = xSemaphoreCreateMutex();

    hist_load();   // до обработчиков: файл читаем один раз при загрузке

    boot_id = esp_random();
    if (!boot_id) boot_id = 1;
    const char* hdr_keys[] = {"X-Id", "X-Question", "X-Time", "X-Tz", "X-Request-Id"};
    server.collectHeaders(hdr_keys, 5);
    server.on("/", HTTP_GET, h_root);
    server.on("/api/state", HTTP_GET, h_state);
    server.on("/api/photo", HTTP_GET, h_photo);
    server.on("/api/question", HTTP_POST, h_question);
    server.on("/api/chat", HTTP_POST, h_chat);
    server.on("/api/answer", HTTP_POST, h_answer);
    server.on("/api/history", HTTP_GET, h_history);
    server.on("/api/fs", HTTP_GET, h_fs);
    server.on("/api/file", HTTP_GET, h_file_get);
    server.on("/api/file", HTTP_POST, h_file_post, h_file_upload);
    server.on("/api/file", HTTP_DELETE, h_file_del);
    ai_ready = true;

    xTaskCreatePinnedToCore(http_task_fn, "ai_http", 8192, nullptr, 1, nullptr, 1);

    lv_timer_create(poll_cb, 300, nullptr);
    ai_link_ensure_server();
}
