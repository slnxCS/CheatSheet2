#include "fonts/fonts.h"
#include "apps/builtin/power_off_app.h"
#include "ui/app_host.h"
#include "ui/theme.h"
#include <lvgl.h>

static lv_obj_t* parent_ref = nullptr;

void power_off_app_open(lv_obj_t* parent) {
    parent_ref = parent;

    lv_obj_set_style_bg_color(parent, lv_color_hex(0x0A1628), 0);

    // Иконка питания
    lv_obj_t* icon = lv_label_create(parent);
    lv_label_set_text(icon, LV_SYMBOL_POWER);
    lv_obj_set_style_text_color(icon, theme_color_accent(), 0);
    lv_obj_set_style_text_font(icon, &lv_font_cyr_28, 0);
    lv_obj_align(icon, LV_ALIGN_CENTER, 0, -30);

    // Текст
    lv_obj_t* lbl = lv_label_create(parent);
    lv_label_set_text(lbl, "Выключение…");
    lv_obj_set_style_text_color(lbl, theme_color_text(), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_cyr_20, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 10);

    lv_obj_t* hint = lv_label_create(parent);
    lv_label_set_text(hint, "отпустите OK");
    lv_obj_set_style_text_color(hint, theme_color_text_muted(), 0);
    lv_obj_set_style_text_font(hint, &lv_font_cyr_14, 0);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 40);

    // Само выключение — отдельная функция в main.cpp (спит только после
    // отпускания OK, чтобы не проснуться мгновенно).
    app_host_request_power_off();
}

void power_off_app_close() {
    parent_ref = nullptr;
}

void power_off_app_button(int button_id, int event) {
    // Кнопки не обрабатываем: уходим в сон, нажатия игнорируются в loop().
    (void)button_id;
    (void)event;
}