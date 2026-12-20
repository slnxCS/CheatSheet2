#pragma once

#include <lvgl.h>

void display_init();
void display_set_brightness(uint8_t percent);
// Погасить ST7789 в чёрный и перевести драйвер в режим сна (DISPOFF + SLPIN).
// Вызывается перед deep sleep: экран не светится остатком картинки, LCD-драйвер
// почти перестаёт потреблять. На пробуждении display_init() сам выходит из сна.
void display_sleep();
lv_display_t* display_get_lvgl();
