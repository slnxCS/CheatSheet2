#pragma once
#include <lvgl.h>

void breakout_game_open(lv_obj_t* parent);
void breakout_game_close();
void breakout_game_button(int button_id, int event);
