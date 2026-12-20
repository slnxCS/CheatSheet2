#include <Arduino.h>
#include <esp_system.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include "fonts/fonts.h"
#include "config/pins.h"
#include "drivers/display.h"
#include "drivers/input.h"
#include "drivers/camera_driver.h"
#include "ui/ui_manager.h"
#include "ui/screens/home_screen.h"
#include "apps/app_registry.h"
#include "apps/app_base.h"
#include "apps/builtin/camera_app.h"
#include "apps/builtin/settings_app.h"
#include "apps/builtin/file_explorer_app.h"
#include "apps/builtin/snake_game.h"
#include "apps/builtin/game_2048.h"
#include "apps/builtin/tetris_game.h"
#include "apps/builtin/flappy_game.h"
#include "apps/builtin/ai_answer_app.h"
#include "apps/builtin/power_off_app.h"
#include "services/lang_service.h"
#include "services/storage_service.h"
#include "services/battery_service.h"
#include "services/wifi_service.h"
#include "services/time_service.h"
#include "services/ai_link.h"
#include "ui/app_host.h"
#include "ui/theme.h"
#include "SD_MMC.h"
#include "LittleFS.h"

static bool in_app = false;
static int current_app_idx = -1;
static int ai_app_idx = -1;

// --- Софт-павер: deep sleep + включение по кнопке OK ---
// Ползунок питания на железе хрупкий (ломался не раз). «Выключено» — это
// deep sleep ESP32 (мкА), а не физический обрыв питания: тогда ползунок
// можно оставить навсегда во «вкл», а включать/выключать по кнопке OK.
//   ВКЛ:  нажатие OK (GPIO 21 — RTC-пин, EXT0 wake на LOW) будит из сна.
//   ВЫКЛ: долгое нажатие OK на домашнем экране уходит в сон.
// Страховки:
//   * POWER_OFF_ARM_MS — сразу после пробуждения игнорируем долгое нажатие,
//     чтобы удержанная для включения кнопка не выключила устройство обратно.
//   * ждём отпускания OK перед сном, иначе (pin уже LOW) ESP проснётся сразу.
#define POWER_OFF_ARM_MS  2000

static bool power_off_requested = false;

static void show_power_off_prompt() {
    lv_obj_t* scr = lv_screen_active();
    lv_obj_t* lbl = lv_label_create(scr);
    lv_label_set_text(lbl, "Сон…\nОтпустите OK");
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(lbl);
}

static void enter_deep_sleep() {
    // На ESP32-S3 esp_deep_sleep_start() с живым WiFi (SoftAP) или активной
    // камерой (DVP DMA) часто падает в panic → reset вместо сна. Поэтому
    // штатно глушим сервисы ДО входа в сон и даём LVGL дорисовать экран
    // и завершить SPI дисплея.
    Serial.println("Sleep: stopping services...");
    lv_timer_handler();          // дорисовать «Сон…», завершить DMA дисплея
    delay(30);                   // дать асинхронному SPI-флашу дисплея финишировать
    display_sleep();             // погасить ST7789 в чёрный (DISPOFF+SLPIN)
    delay(5);                    // дать командам дисплея уйти по SPI
    if (wifi_service_running()) wifi_service_stop();
    if (camera_is_ready()) camera_deinit();
    Serial.println("Sleep: deep sleep, wake on OK (GPIO 21)");
    Serial.flush();
    // OK активен-низким уровнем. Pull-up задаём через RTC-API (driver/rtc_io.h) —
    // именно он переживает deep sleep. Если оставить только gpio_pullup_en,
    // на некоторых S3 пин во сне «плавает» LOW и EXT0 будит мгновенно → это
    // выглядит как перезагрузка (а не как сон).
    gpio_pullup_en(GPIO_NUM_21);
    rtc_gpio_pullup_en(GPIO_NUM_21);
    rtc_gpio_pulldown_dis(GPIO_NUM_21);
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_21, 0);  // нажатие OK (LOW) → пробуждение
    esp_deep_sleep_start();                         // дальше не возвращаемся
    // не достигается: сон бесконечен до нажатия OK
    while (true) { delay(1000); }
}

static void request_power_off() {
    if (millis() < POWER_OFF_ARM_MS) return;   // не выключать сразу после пробуждения
    power_off_requested = true;
    show_power_off_prompt();
}

// Публичный вход для приложения «Сон».
void app_host_request_power_off() {
    request_power_off();
}

// --- Диагностика на экране (юзер не подключает USB) ---
// Показывает причину последней перезагрузки в правом верхнем углу ~5 с,
// чтобы понять: deep sleep реально падает в panic или просто просыпается
// мгновенно (тоже выглядит как «перезагрузка»).
static lv_obj_t* boot_diag_label = nullptr;

static const char* reset_reason_name(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:   return "Power-on";
        case ESP_RST_EXT:       return "External";
        case ESP_RST_SW:        return "SW reset/panic";
        case ESP_RST_PANIC:     return "Panic";
        case ESP_RST_INT_WDT:   return "Int WDT";
        case ESP_RST_TASK_WDT:  return "Task WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "Deep sleep wake";
        case ESP_RST_BROWNOUT:  return "Brownout";
        default:                return "Unknown";
    }
}

static void boot_diag_hide(lv_timer_t* t) {
    if (boot_diag_label) { lv_obj_delete(boot_diag_label); boot_diag_label = nullptr; }
    lv_timer_del(t);
}

static void show_boot_reset_diagnostic() {
    lv_obj_t* scr = lv_screen_active();
    lv_obj_t* lbl = lv_label_create(scr);
    lv_label_set_text_fmt(lbl, "rst: %s",
                          reset_reason_name(esp_reset_reason()));
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFAA00), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_cyr_12, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_RIGHT, -6, 2);
    boot_diag_label = lbl;
    lv_timer_t* tm = lv_timer_create(boot_diag_hide, 5000, NULL);
    lv_timer_set_repeat_count(tm, 1);
}

static void init_fs() {
    storage_set_constrain(LittleFS.begin(true) ? 0 : -1);

    SD_MMC.setPins(39,38,40);
    storage_set_constrain(SD_MMC.begin("/sdcard", true) ? 1 : 0);
}

static void host_open(int idx) {
    current_app_idx = idx;
    in_app = true;
    ui_manager_switch(SCREEN_APP);
    app_registry_open(idx, lv_screen_active());
}

static void host_close_to_home() {
    app_registry_close(current_app_idx);
    in_app = false;
    current_app_idx = -1;
    ui_manager_reload_home();
}

// --- app_host: программное открытие (ai_link → экран «ИИ») ---

void app_host_open_index(int idx) {
    if (idx < 0 || idx >= app_registry_count()) return;
    if (in_app) {
        if (current_app_idx == idx) return;
        // Переключение: закрыть текущее приложение без возврата на домой
        app_registry_close(current_app_idx);
        current_app_idx = -1;
        in_app = false;
    }
    host_open(idx);
}

bool app_host_in_app() { return in_app; }
int  app_host_current() { return current_app_idx; }
int  app_host_ai_index() { return ai_app_idx; }

static void on_button(ButtonId id, ButtonEvent event) {
    if (in_app) {
        if (id == BTN_ID_OK && event == BTN_EVENT_LONG_PRESSED) {
            host_close_to_home();
            return;
        }
        // PRESSED и LONG_PRESSED тоже пробрасываем: PRESSED — игры (Flappy)
        // реагируют на нажатие, LONG (кроме OK — он выходит из приложения) —
        // переключение режима превью в камере. Остальные приложения
        // фильтруют по BTN_EVENT_CLICKED.
        if (event == BTN_EVENT_CLICKED || event == BTN_EVENT_PRESSED ||
            event == BTN_EVENT_LONG_PRESSED) {
            AppContext* app = app_registry_get_running();
            if (app && app->on_button) {
                app->on_button((int)id, (int)event);
            }
        }
        return;
    }

    // На домашнем экране: долгое нажатие OK = выключить (deep sleep).
    if (id == BTN_ID_OK && event == BTN_EVENT_LONG_PRESSED) {
        request_power_off();
        return;
    }

    if (event != BTN_EVENT_CLICKED) return;

    int selected = home_screen_get_selected();
    int count = home_screen_get_app_count();
    if (count == 0) return;

    // Раскладка сетки неровная: ряды по 3, 4, 3 иконки (APP_GRID_ROW_LENS).
    // Линейный ±APP_GRID_COLS давал прыжки: со 2-го ряда DOWN попадал не
    // в начало 3-го ряда, а в конец 2-го. Считаем строку/колонку явно.
    static const int row_lens[3] = APP_GRID_ROW_LENS;

    int row = 0, col = 0, row_base = 0;
    for (int r = 0; r < 3; r++) {
        if (selected < row_base + row_lens[r]) {
            row = r;
            col = selected - row_base;
            break;
        }
        row_base += row_lens[r];
        row = r;          // selected за пределами рядов — держим последнюю строку
        col = 0;
    }

    switch (id) {
        case BTN_ID_UP:
            if (row > 0) {
                int prev_base = row_base - row_lens[row - 1];
                int prev_len  = row_lens[row - 1];
                int tgt = prev_base + (col < prev_len ? col : prev_len - 1);
                if (tgt < count) selected = tgt;
            }
            break;
        case BTN_ID_DOWN:
            if (row < 2) {
                int next_base = row_base + row_lens[row];
                int next_len  = row_lens[row + 1];
                int tgt = next_base + (col < next_len ? col : next_len - 1);
                // Ряд неполный (последний ряд обрезан по числу приложений):
                // если своё место занято/не существует — встаём на крайний левый
                // свободный слот ряда, а не застреваем наверху.
                if (tgt >= count) tgt = (next_base < count) ? count - 1 : selected;
                selected = tgt;
            }
            break;
        case BTN_ID_LEFT:
            if (selected > 0) selected--;
            break;
        case BTN_ID_RIGHT:
            if (selected < count - 1) selected++;
            break;
        case BTN_ID_OK:
            host_open(selected);
            return;
        default:
            break;
    }

    home_screen_set_selected(selected);
}

void setup() {
    Serial.begin(115200);
    delay(1000);

    Serial.println("=== CheatSheet2 ===");
    // Причина рестарта: 3=panic, 4=кормление WDT, 9=питание — ловим вылеты
    Serial.printf("Reset reason: %d\n", (int)esp_reset_reason());
    if (esp_reset_reason() == ESP_RST_DEEPSLEEP) {
        Serial.println("Woke from deep sleep (OK press)");
    }
    Serial.printf("CPU freq: %d MHz\n", getCpuFrequencyMhz());
    Serial.printf("Free heap: %u bytes\n", (unsigned)ESP.getFreeHeap());

    if (psramFound()) {
        Serial.printf("PSRAM: %u bytes free\n", (unsigned)ESP.getFreePsram());
    } else {
        Serial.println("WARNING: PSRAM not found!");
    }

    Serial.println("[1/6] Display...");
    display_init();
    Serial.println("[1/6] Display DONE");

    Serial.println("[2.7/6] Battery...");
    battery_init();

    Serial.println("[2/6] Input...");
    input_init();
    input_set_callback(on_button);
    Serial.println("[2/6] Input DONE");

    Serial.println("[2.5/6] Language...");
    lang_init();
    Serial.printf("[2.5/6] Language: %d\n", lang_get());

    Serial.println("[2.6/6] Storage...");
    storage_init();
    Serial.printf("[2.6/6] Storage: %d\n", storage_get());

    Serial.println("[3/6] Apps...");
    app_registry_init();
    app_registry_add(lang_str_app_camera(),  LV_SYMBOL_IMAGE,  camera_app_open,  camera_app_close, camera_app_button);
    app_registry_add(lang_str_app_settings(), LV_SYMBOL_SETTINGS, settings_app_open, settings_app_close, settings_app_button);
    app_registry_add(lang_str_app_explorer(), LV_SYMBOL_DIRECTORY, file_explorer_open, file_explorer_close, file_explorer_button);
    app_registry_add("Snake", LV_SYMBOL_PLAY, snake_game_open, snake_game_close, snake_game_button);
    app_registry_add("2048", LV_SYMBOL_PLAY, game_2048_open, game_2048_close, game_2048_button);
    app_registry_add("Tetris", LV_SYMBOL_PLAY, tetris_game_open, tetris_game_close, tetris_game_button);
    app_registry_add("Flappy", LV_SYMBOL_PLAY, flappy_game_open, flappy_game_close, flappy_game_button);
    ai_app_idx = app_registry_add(lang_str_app_ai(), LV_SYMBOL_EDIT,
                                  ai_answer_app_open, ai_answer_app_close,
                                  ai_answer_app_button);
    app_registry_add("Сон", LV_SYMBOL_POWER,
                     power_off_app_open, power_off_app_close,
                     power_off_app_button);
    Serial.printf("[3/6] Apps registered: %d\n", app_registry_count());

    Serial.println("[4/6] UI...");
    ui_manager_init();
    Serial.println("[4/6] UI DONE");

    Serial.println("[5/6] Registering apps on home...");
    for (int i = 0; i < app_registry_count() && i < APP_GRID_COLS * APP_GRID_ROWS; i++) {
        AppContext* app = app_registry_get(i);
        if (app) {
            home_screen_register_app(app->name, app->icon_symbol, nullptr);
        }
    }
    Serial.println("[5/6] Apps registered on home");

    Serial.println("[6/6] Boot complete!");

    init_fs();
    time_service_boot_restore();   // /clock → время переживает ребут

    // WiFi SoftAP («CSCAM») + HTTP-мост «устройство → телефон → ИИ».
    // Порядок важен: сначала WiFi (init может ничего не запустить, если
    // выключен в настройках), затем ai_link — сервер начнётся только
    // при реально поднятом AP (см. ai_link_ensure_server).
    Serial.println("[7/7] WiFi + AI link...");
    wifi_service_init();
    ai_link_init();
    Serial.println("[7/7] WiFi + AI link DONE");

    // Короткая метка причины загрузки (правый верх) — чтобы без USB понять,
    // почему устройство оказалось здесь: сон-пробуждение или паника.
    show_boot_reset_diagnostic();
}

static unsigned long last_tick = 0;

void loop() {
    unsigned long now = millis();
    lv_tick_inc(now - last_tick);
    last_tick = now;

    if (power_off_requested) {
        // Не обрабатываем кнопки (иначе отпускание OK откроет приложение).
        // Спим только после отпускания OK, иначе (pin уже LOW) проснёмся сразу.
        if (digitalRead(PIN_BTN_OK) == HIGH) {
            enter_deep_sleep();
        }
        lv_timer_handler();   // держим «Выключение…» на экране
        delay(5);
        return;
    }

    input_update();
    ui_manager_update();
    lv_timer_handler();
    camera_app_warm_poll();   // погасить «тёплую» камеру после 60 с простоя
    delay(2);
}
