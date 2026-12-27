#pragma once

#include <lvgl.h>

struct AiPrompt;

void camera_app_open(lv_obj_t* parent);
void camera_app_close();
void camera_app_button(int button_id, int event);

// Фоновый снимок с общим путём для камеры и чата «ИИ».
bool camera_app_capture_start(const AiPrompt* prompt = nullptr);              // false = уже идёт или задача не запустилась
int  camera_app_capture_poll(unsigned* kb);   // -1 = нет; 0..3 = идёт (3 = кадр снят,
                                              // идёт сохранение); 4 = успех (kb = КБ);
                                              // 5 = ошибка
const char* camera_app_capture_error();
// «Тёплая» камера: после снимка/закрытия приложения не гасим 60 с —
// повторный снимок/открытие без camera_init. Гаснет из loop() этим вызовом:
void camera_app_warm_poll();
void camera_shutdown();

// Видоискатель для другого приложения (чат «ИИ»): живое превью во весь
// экран поверх чата. Снимок делает camera_app_capture_start («OK» в чате),
// этапы опрашиваются как обычно; после снимка — camera_viewfinder_resume.
bool camera_viewfinder_open(lv_obj_t* parent);   // false = камера занята/не открылась
void camera_viewfinder_close();                  // no-op, если не открыт
void camera_viewfinder_resume();                 // снова выдавать кадры после снимка
bool camera_viewfinder_active();
