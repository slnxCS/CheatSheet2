#include "apps/builtin/ai_answer_app.h"
#include "apps/builtin/camera_app.h"
#include "drivers/input.h"
#include "fonts/fonts.h"
#include "services/ai_link.h"
#include "services/lang_service.h"
#include "ui/theme.h"
#include <Preferences.h>
#include <algorithm>
#include <cstring>

namespace {

constexpr int width = 320;
constexpr int height = 240;
constexpr int scroll_step = 36;

lv_obj_t* root = nullptr;
lv_obj_t* chat = nullptr;
lv_obj_t* status = nullptr;
lv_obj_t* tools[3] = {};
lv_obj_t* length_label = nullptr;
lv_timer_t* timer = nullptr;
lv_obj_t* finder_hint = nullptr;
lv_obj_t* keyboard = nullptr;
lv_obj_t* draft_label = nullptr;
lv_obj_t* keys[4][11] = {};
bool vf_open = false;
bool capturing = false;
int capture_stage = -1;
int action = 0;
uint32_t displayed_history = 0;
AiHistEntry entry;
AiPrompt draft;
bool length_loaded = false;
bool follow_bottom = true;
int key_row = 0;
int key_col = 0;
int layout = 0;
bool capitals = false;

constexpr const char* lower[3][3] = {
    {"йцукенгшщзх", "фывапролджэ", "ячсмитьбюёъ"},
    {"qwertyuiop-", "asdfghjkl,.", "zxcvbnm!?;:"},
    {"1234567890%", "+-*/=()[]<>", ".,!?;:'\"_#@"}
};
constexpr const char* upper[2][3] = {
    {"ЙЦУКЕНГШЩЗХ", "ФЫВАПРОЛДЖЭ", "ЯЧСМИТЬБЮЁЪ"},
    {"QWERTYUIOP-", "ASDFGHJKL,.", "ZXCVBNM!?;:"}
};
enum KeyboardAction { Layout, Shift, Space, Erase, Camera, Ask, Back };
constexpr int action_keys = 7;

const char* tr(const char* ru, const char* en) {
    return lang_get() == LANG_RU ? ru : en;
}

static void flat(lv_obj_t* obj, lv_color_t bg, int radius = 0) {
    lv_obj_set_style_bg_color(obj, bg, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* label(lv_obj_t* parent, const char* text, const lv_font_t* font = &lv_font_cyr_14) {
    lv_obj_t* obj = lv_label_create(parent);
    lv_label_set_text(obj, text);
    lv_obj_set_style_text_color(obj, theme_color_text(), 0);
    lv_obj_set_style_text_font(obj, font, 0);
    return obj;
}

void set_status(const char* value) {
    if (status) lv_label_set_text(status, value);
}

const char* length_name() {
    switch (draft.length) {
        case AiReplyLength::Short: return tr("Короткий", "Short");
        case AiReplyLength::Long: return tr("Длинный", "Long");
        default: return tr("Средний", "Medium");
    }
}

void load_length() {
    if (length_loaded) return;
    Preferences prefs;
    if (prefs.begin("ai_ui", true)) {
        uint8_t stored = prefs.getUChar("length", 1);
        if (stored <= 2) draft.length = (AiReplyLength)stored;
        prefs.end();
    }
    length_loaded = true;
}

void cycle_length() {
    draft.length = (AiReplyLength)(((int)draft.length + 1) % 3);
    Preferences prefs;
    if (prefs.begin("ai_ui", false)) {
        prefs.putUChar("length", (uint8_t)draft.length);
        prefs.end();
    }
    lv_label_set_text(length_label, length_name());
    set_status(tr("Длина следующего ответа", "Next reply length"));
}

int scroll_max() {
    return std::max(0, (int)lv_obj_get_scroll_y(chat) + (int)lv_obj_get_scroll_bottom(chat));
}

void scroll_chat(int delta) {
    lv_obj_update_layout(chat);
    const int next = std::max(0, std::min((int)lv_obj_get_scroll_y(chat) + delta, scroll_max()));
    lv_obj_scroll_to_y(chat, next, LV_ANIM_OFF);
    follow_bottom = next >= scroll_max() - 4;
}

void add_message(const char* text, bool question, bool event = false) {
    auto* line = label(chat, text, event ? &lv_font_cyr_12 : &lv_font_cyr_14);
    lv_obj_set_width(line, LV_PCT(100));
    lv_label_set_long_mode(line, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(line, 1, 0);
    lv_obj_set_style_text_color(line, question ? theme_color_accent() :
                                event ? theme_color_text_muted() : theme_color_text(), 0);
    if (question) lv_obj_set_style_pad_top(line, 3, 0);
}

void add_turn_divider() {
    auto* divider = lv_obj_create(chat);
    lv_obj_remove_style_all(divider);
    lv_obj_set_size(divider, LV_PCT(100), 1);
    lv_obj_set_style_bg_color(divider, theme_color_text_muted(), 0);
    lv_obj_set_style_bg_opa(divider, LV_OPA_50, 0);
    lv_obj_set_style_margin_top(divider, 5, 0);
    lv_obj_set_style_margin_bottom(divider, 3, 0);
    lv_obj_clear_flag(divider, LV_OBJ_FLAG_SCROLLABLE);
}

void rebuild_chat() {
    const int scroll = std::max(0, (int)lv_obj_get_scroll_y(chat));
    lv_obj_clean(chat);
    const int count = ai_link_history_count();
    bool have_entry = false;
    for (int i = 0; i < count; i++) {
        if (!ai_link_history_get(i, &entry)) continue;
        if (have_entry) add_turn_divider();
        if (entry.type == 0) {
            char text[64];
            snprintf(text, sizeof(text), "%s  %s", entry.time, tr("Фото сохранено", "Photo saved"));
            add_message(text, false, true);
        } else {
            if (entry.q[0]) add_message(entry.q, true);
            add_message(entry.a[0] ? entry.a : "…", false);
        }
        have_entry = true;
    }
    if (!count) add_message(tr("Сделайте фото или задайте вопрос", "Take a photo or type a question"), false, true);
    lv_obj_update_layout(chat);
    const int limit = scroll_max();
    lv_obj_scroll_to_y(chat, follow_bottom ? limit : std::min(scroll, limit), LV_ANIM_OFF);
}

void style_actions() {
    for (int i = 0; i < 3; i++) {
        lv_obj_set_style_bg_color(tools[i], i == action ? theme_color_accent() : theme_color_panel(), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(tools[i], 0),
                                    i == action ? lv_color_hex(0x08131C) : theme_color_text(), 0);
    }
}

void close_finder() {
    if (!vf_open) return;
    if (finder_hint) {
        lv_obj_delete(finder_hint);
        finder_hint = nullptr;
    }
    camera_viewfinder_close();
    vf_open = false;
}

void close_keyboard() {
    if (!keyboard) return;
    lv_obj_delete(keyboard);
    keyboard = nullptr;
    draft_label = nullptr;
}

bool request_busy() {
    if (!ai_link_request_pending()) return false;
    set_status(tr("Ждём ответ от телефона", "Waiting for the phone"));
    return true;
}

void open_finder() {
    if (request_busy()) return;
    if (!camera_viewfinder_open(root)) {
        set_status(tr("Камера недоступна", "Camera unavailable"));
        return;
    }
    vf_open = true;
    finder_hint = label(root, draft.text[0]
        ? tr("OK: фото + текст   ←: назад   →: текст", "OK: photo + text   ←: back   →: edit")
        : tr("OK: снять и отправить   ←: назад", "OK: take and send   ←: back"), &lv_font_cyr_12);
    flat(finder_hint, theme_color_panel(), 6);
    lv_obj_set_style_pad_all(finder_hint, 4, 0);
    lv_obj_align(finder_hint, LV_ALIGN_BOTTOM_MID, 0, -4);
}

void update_draft() {
    if (!draft.text[0]) {
        lv_label_set_text(draft_label, tr("Текст вопроса…", "Type a question…"));
        return;
    }
    const char* tail = draft.text + strlen(draft.text);
    for (int count = 0; count < 66 && tail > draft.text; count++) {
        do { --tail; } while (tail > draft.text && ((uint8_t)*tail & 0xC0) == 0x80);
    }
    lv_label_set_text_fmt(draft_label, "%s%s", tail == draft.text ? "" : "…", tail);
}

int max_keys(int row) {
    return row == 3 ? action_keys : 11;
}

const char* keyboard_action(int col) {
    switch (col) {
        case Layout: return layout == 0 ? "RU" : layout == 1 ? "EN" : "123";
        case Shift: return capitals ? "↑!" : "↑";
        case Space: return tr("Пробел", "Space");
        case Erase: return "←X";
        case Camera: return tr("К фото", "+ Photo");
        case Ask: return tr("Задать", "Ask");
        default: return tr("Назад", "Back");
    }
}

// Every character in these layouts is ASCII or a two-byte Cyrillic letter.
void key_text(int row, int col, char out[3]) {
    const char* p = capitals && layout < 2 ? upper[layout][row] : lower[layout][row];
    for (int i = 0; i < col; i++) p += (uint8_t)*p < 0x80 ? 1 : 2;
    out[0] = p[0];
    out[1] = (uint8_t)p[0] < 0x80 ? 0 : p[1];
    out[2] = 0;
}

void draw_keyboard_keys() {
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < max_keys(row); col++) {
            const bool selected = row == key_row && col == key_col;
            lv_obj_t* obj = keys[row][col];
            lv_obj_set_style_bg_color(obj, selected ? theme_color_accent() : theme_color_panel(), 0);
            lv_obj_t* key = lv_obj_get_child(obj, 0);
            char text[3];
            if (row != 3) key_text(row, col, text);
            lv_label_set_text(key, row == 3 ? keyboard_action(col) : text);
            lv_obj_set_style_text_color(key, selected ? lv_color_hex(0x08131C) : theme_color_text(), 0);
        }
    }
}

void open_keyboard() {
    close_finder();
    keyboard = lv_obj_create(root);
    lv_obj_set_size(keyboard, width, height);
    flat(keyboard, lv_color_hex(0x0A1628));
    draft_label = label(keyboard, "");
    lv_obj_set_pos(draft_label, 8, 8);
    lv_obj_set_size(draft_label, width - 16, 58);
    lv_label_set_long_mode(draft_label, LV_LABEL_LONG_WRAP);
    update_draft();

    for (int row = 0; row < 4; row++) {
        const int n = max_keys(row);
        for (int col = 0; col < n; col++) {
            const int left = 4 + col * (width - 8) / n;
            const int right = 4 + (col + 1) * (width - 8) / n;
            lv_obj_t* obj = lv_obj_create(keyboard);
            flat(obj, theme_color_panel(), 5);
            lv_obj_set_pos(obj, left, 72 + 38 * row);
            lv_obj_set_size(obj, right - left - 2, 34);
            lv_obj_center(label(obj, "", row == 3 ? &lv_font_cyr_10 : &lv_font_cyr_14));
            keys[row][col] = obj;
        }
    }
    key_row = key_col = 0;
    layout = lang_get() == LANG_RU ? 0 : 1;
    capitals = false;
    draw_keyboard_keys();
}

void type_key() {
    if (key_row < 3) {
        char text[3];
        key_text(key_row, key_col, text);
        if (strlen(draft.text) + strlen(text) < sizeof(draft.text)) strcat(draft.text, text);
        update_draft();
        return;
    }
    size_t size = strlen(draft.text);
    switch (key_col) {
        case Layout:
            layout = (layout + 1) % 3;
            break;
        case Shift:
            capitals = !capitals;
            break;
        case Space:
            if (size && draft.text[size - 1] != ' ' && size + 1 < sizeof(draft.text)) strcat(draft.text, " ");
            break;
        case Erase:
            if (size) {
                while (--size > 0 && ((uint8_t)draft.text[size] & 0xC0) == 0x80) {}
                draft.text[size] = 0;
            }
            break;
        case Camera:
            close_keyboard();
            open_finder();
            return;
        case Ask:
            if (ai_link_request_text(draft)) {
                draft.text[0] = 0;
                follow_bottom = true;
                close_keyboard();
                set_status(tr("Вопрос отправлен", "Question queued"));
                return;
            }
            if (draft.text[0]) lv_label_set_text(draft_label, tr("Дождитесь ответа", "Wait for the reply"));
            return;
        case Back:
            close_keyboard();
            return;
    }
    update_draft();
    draw_keyboard_keys();
}

void keyboard_button(int button) {
    switch (button) {
        case BTN_ID_UP: key_row = std::max(0, key_row - 1); break;
        case BTN_ID_DOWN: key_row = std::min(3, key_row + 1); break;
        case BTN_ID_LEFT: key_col = std::max(0, key_col - 1); break;
        case BTN_ID_RIGHT: key_col++; break;
        case BTN_ID_OK: type_key(); return;
    }
    key_col = std::min(key_col, max_keys(key_row) - 1);
    draw_keyboard_keys();
}

void refresh(lv_timer_t*) {
    if (capturing) {
        const int stage = camera_app_capture_poll(nullptr);
        if (stage != capture_stage) {
            capture_stage = stage;
            if (stage == 2 || stage == 3) {
                if (finder_hint) lv_label_set_text(finder_hint,
                    stage == 2 ? lang_str_camera_shooting() : lang_str_camera_saving());
            } else if (stage == 4 || stage == 5) {
                capturing = false;
                close_finder();
                if (stage == 4) {
                    draft.text[0] = 0;
                    follow_bottom = true;
                    set_status(tr("Фото в очереди", "Photo queued"));
                } else {
                    set_status(camera_app_capture_error());
                }
            }
        }
    }
    const uint32_t seq = ai_link_history_seq();
    if (seq != displayed_history) {
        displayed_history = seq;
        rebuild_chat();
        if (ai_link_state() == AI_LINK_ANSWERED && !ai_link_request_pending()) {
            set_status(tr("Ответ получен", "Reply received"));
        }
    }
}

} // namespace

void ai_answer_app_open(lv_obj_t* parent) {
    load_length();
    root = lv_obj_create(parent);
    lv_obj_set_size(root, width, height);
    flat(root, lv_color_hex(0x0A1628));
    action = 0;
    capturing = false;
    vf_open = false;
    follow_bottom = true;
    displayed_history = ai_link_history_seq();

    status = label(root, "", &lv_font_cyr_12);
    lv_obj_set_pos(status, 8, 3);
    lv_obj_set_width(status, width - 16);
    lv_label_set_long_mode(status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(status, theme_color_text_muted(), 0);
    set_status(ai_link_request_pending() ? tr("Ждём ответ от телефона", "Waiting for the phone") :
               draft.text[0] ? tr("Текст готов к фото", "Text ready to attach") :
               tr("↑↓ лента   ←→ действия", "↑↓ history   ←→ actions"));

    chat = lv_obj_create(root);
    flat(chat, lv_color_hex(0x0A1628));
    lv_obj_set_pos(chat, 3, 20);
    lv_obj_set_size(chat, width - 6, 184);
    lv_obj_add_flag(chat, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_elastic(chat, false);
    lv_obj_set_scroll_momentum(chat, false);
    lv_obj_set_scroll_chain_ver(chat, false);
    lv_obj_set_scroll_dir(chat, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(chat, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_pad_all(chat, 5, 0);
    lv_obj_set_style_pad_row(chat, 3, 0);
    lv_obj_set_flex_flow(chat, LV_FLEX_FLOW_COLUMN);
    rebuild_chat();

    const char* labels[] = {tr("Фото", "Photo"), tr("Текст", "Text"), length_name()};
    const int sizes[] = {90, 90, 128};
    int x = 4;
    for (int i = 0; i < 3; i++) {
        auto* tool = tools[i] = lv_obj_create(root);
        flat(tool, theme_color_panel(), 7);
        lv_obj_set_pos(tool, x, 207);
        lv_obj_set_size(tool, sizes[i], 29);
        lv_obj_t* title = label(tool, labels[i]);
        lv_obj_center(title);
        if (i == 2) length_label = title;
        x += sizes[i] + 2;
    }
    style_actions();
    timer = lv_timer_create(refresh, 100, nullptr);
}

void ai_answer_app_close() {
    close_keyboard();
    close_finder();
    if (timer) {
        lv_timer_del(timer);
        timer = nullptr;
    }
    if (root) lv_obj_delete(root);
    root = chat = status = nullptr;
}

void ai_answer_app_button(int button, int event) {
    if (event != BTN_EVENT_CLICKED) return;
    if (keyboard) {
        keyboard_button(button);
        return;
    }
    if (vf_open) {
        if (capturing) return;
        if (button == BTN_ID_LEFT) close_finder();
        else if (button == BTN_ID_RIGHT) open_keyboard();
        else if (button == BTN_ID_OK && !request_busy()) {
            capturing = camera_app_capture_start(&draft);
            capture_stage = -1;
            if (!capturing) lv_label_set_text(finder_hint, lang_str_camera_error());
        }
        return;
    }

    switch (button) {
        case BTN_ID_LEFT:
        case BTN_ID_RIGHT:
            action = (action + (button == BTN_ID_RIGHT ? 1 : 2)) % 3;
            style_actions();
            break;
        case BTN_ID_UP: scroll_chat(-scroll_step); break;
        case BTN_ID_DOWN: scroll_chat(scroll_step); break;
        case BTN_ID_OK:
            if (action == 0) open_finder();
            else if (action == 1) open_keyboard();
            else cycle_length();
            break;
    }
}
