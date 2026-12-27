#include "drivers/camera_driver.h"
#include "config/pins.h"
#include <Arduino.h>

#ifdef BOARD_HAS_PSRAM
#include "esp_camera.h"
#include "esp_timer.h"

static bool cam_ready = false;
static camera_fb_t* current_fb = nullptr;
static int current_focus = -1;

bool camera_init() {
    if (cam_ready) return true;   // уже «тёплая» (см. camera_app_warm_poll):
                                  // повторный esp_camera_init = паника
    camera_config_t config = {};
    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer = LEDC_TIMER_0;
    config.pin_d0 = PIN_CAM_D0;
    config.pin_d1 = PIN_CAM_D1;
    config.pin_d2 = PIN_CAM_D2;
    config.pin_d3 = PIN_CAM_D3;
    config.pin_d4 = PIN_CAM_D4;
    config.pin_d5 = PIN_CAM_D5;
    config.pin_d6 = PIN_CAM_D6;
    config.pin_d7 = PIN_CAM_D7;
    config.pin_xclk = PIN_CAM_XCLK;
    config.pin_pclk = PIN_CAM_PCLK;
    config.pin_vsync = PIN_CAM_VSYNC;
    config.pin_href = PIN_CAM_HREF;
    config.pin_sccb_sda = PIN_CAM_SDA;
    config.pin_sccb_scl = PIN_CAM_SCL;
    config.pin_pwdn = -1;
    config.pin_reset = -1;
    config.xclk_freq_hz = 20000000;
    config.pixel_format = PIXFORMAT_JPEG;

    if (psramFound()) {
        config.frame_size = FRAMESIZE_UXGA;
        config.jpeg_quality = 4;
        config.fb_count = 2;
        config.grab_mode = CAMERA_GRAB_LATEST;
        config.fb_location = CAMERA_FB_IN_PSRAM;
    } else {
        config.frame_size = FRAMESIZE_VGA;
        config.jpeg_quality = 12;
        config.fb_location = CAMERA_FB_IN_DRAM;
        config.fb_count = 1;
    }

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        Serial.printf("Camera init failed: 0x%x\n", err);
        cam_ready = false;
        return false;
    }

    sensor_t* s = esp_camera_sensor_get();
    if (s) {
        s->set_sharpness(s, 1);
        s->set_hmirror(s, 1);
        s->set_vflip(s, 1);
    }

    cam_ready = true;
    Serial.printf("Camera OK (%s)\n", psramFound() ? "UXGA" : "VGA");
    return true;
}

void camera_deinit() {
    if (!cam_ready) return;   // не инициализирована — deinit не нужен
    esp_camera_deinit();
    cam_ready = false;
    current_fb = nullptr;
    current_focus = -1;
}

bool camera_capture(uint8_t** buf, size_t* len) {
    return camera_capture_after(buf, len, 0);
}

void camera_release() {
    if (current_fb) {
        esp_camera_fb_return(current_fb);
        current_fb = nullptr;
    }
}

bool camera_capture_after(uint8_t** buf, size_t* len, int64_t after_us) {
    if (!cam_ready || current_fb) return false;

    const int64_t deadline = esp_timer_get_time() + 700000;
    do {
        camera_fb_t* frame = esp_camera_fb_get();
        if (!frame) return false;

        const int64_t frame_us = (int64_t)frame->timestamp.tv_sec * 1000000 +
                                 frame->timestamp.tv_usec;
        if (frame_us >= after_us) {
            current_fb = frame;
            *buf = frame->buf;
            *len = frame->len;
            return true;
        }
        esp_camera_fb_return(frame);
    } while (esp_timer_get_time() < deadline);
    return false;
}

bool camera_is_ready() {
    return cam_ready;
}

void camera_set_brightness(int val) {
    if (!cam_ready) return;
    sensor_t* s = esp_camera_sensor_get();
    if (s) s->set_brightness(s, val);
}

bool camera_set_focus(int pos) {
    if (!cam_ready || pos < 0 || pos > 1023) return false;
    sensor_t* sensor = esp_camera_sensor_get();
    if (!sensor || sensor->id.PID != OV5640_PID) return false;
    if (pos == current_focus) return true;

    // OV5640, table 7-6: update the 10-bit VCM target, preserving slew settings.
    const int low = sensor->get_reg(sensor, 0x3602, 0xFF);
    const int high = sensor->get_reg(sensor, 0x3603, 0xFF);
    if (low < 0 || high < 0 ||
        sensor->set_reg(sensor, 0x3602, 0xFF, (low & 0x0F) | ((pos & 0x0F) << 4)) != 0 ||
        sensor->set_reg(sensor, 0x3603, 0xFF, (high & 0x40) | (pos >> 4)) != 0) {
        current_focus = -1;
        return false;
    }
    current_focus = pos;
    return true;
}

#else

bool camera_init() {
    Serial.println("Camera not available without PSRAM");
    return false;
}
void camera_deinit() {}
bool camera_capture(uint8_t** buf, size_t* len) { return false; }
bool camera_capture_after(uint8_t** buf, size_t* len, int64_t after_us) { return false; }
void camera_release() {}
bool camera_is_ready() { return false; }
void camera_set_brightness(int val) {}
bool camera_set_focus(int pos) { return false; }

#endif
