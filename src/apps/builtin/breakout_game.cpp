#include "apps/builtin/breakout_game.h"
#include "drivers/input.h"
#include "fonts/fonts.h"
#include "ui/theme.h"
#include "services/game_records.h"
#include <Arduino.h>
#include <cmath>

namespace {
constexpr int W = 320, H = 240, BRICK_COLS = 8, BRICK_ROWS = 5;
constexpr int BRICK_W = 32, BRICK_H = 11, BRICK_GAP = 4;
constexpr int BRICK_X = 16, BRICK_Y = 40;
constexpr int PADDLE_W = 58, PADDLE_H = 7, PADDLE_Y = 218, BALL = 8;
constexpr int MAX_BALLS = 16, LEVEL_COUNT = 20, BONUS_W = 24, BONUS_H = 14;
enum State { MENU, PLAYING, OVER, WON };

// Each level has its own five-row brick silhouette. Bit 0 is the left brick.
constexpr uint8_t LEVELS[LEVEL_COUNT][BRICK_ROWS] = {
    {0xFF,0xFF,0xFF,0xFF,0xFF}, {0x81,0xC3,0xE7,0xFF,0xFF},
    {0x18,0x3C,0x7E,0xFF,0x7E}, {0xAA,0x55,0xAA,0x55,0xAA},
    {0xFF,0x81,0xBD,0x81,0xFF}, {0xC3,0xE7,0xFF,0x7E,0x3C},
    {0xF0,0xF0,0x0F,0x0F,0xFF}, {0x99,0x66,0x99,0x66,0xFF},
    {0xFF,0xDB,0xC3,0xDB,0xFF}, {0x81,0xFF,0xDB,0xFF,0x81},
    {0xCC,0xCC,0x33,0x33,0xFF}, {0x7E,0x42,0x5A,0x42,0x7E},
    {0xE7,0xC3,0x99,0xBD,0xFF}, {0xFF,0x00,0xFF,0x00,0xFF},
    {0xF3,0xE7,0xCF,0x9F,0xFF}, {0xDB,0xDB,0x7E,0xDB,0xDB},
    {0xFF,0x81,0xFF,0x81,0xFF}, {0xBD,0xDB,0xE7,0xDB,0xBD},
    {0xFF,0xF7,0xEF,0xDF,0xBF}, {0xFF,0x99,0xBD,0xBD,0xFF}
};
constexpr uint32_t ROW_COLORS[BRICK_ROWS] = {0xFF667A,0xFF9E52,0xF5D65C,0x4CCB91,0x53B7F2};

struct BallState { float x = 0, y = 0, vx = 0, vy = 0; bool active = false; lv_obj_t* obj = nullptr; };
lv_obj_t* board = nullptr;
lv_obj_t* paddle = nullptr;
lv_obj_t* bricks[BRICK_ROWS][BRICK_COLS] = {};
lv_obj_t* score_label = nullptr;
lv_obj_t* overlay = nullptr;
lv_obj_t* hint = nullptr;
lv_obj_t* bonus = nullptr;
lv_obj_t* bonus_text = nullptr;
lv_timer_t* timer = nullptr;
BallState balls[MAX_BALLS];
State state = MENU;
int paddle_x = (W - PADDLE_W) / 2;
int score = 0, best_score = 0, lives = 3, level = 1, remaining = 0, ball_count = 0;
float bonus_x = 0, bonus_y = 0;
bool bonus_active = false, waiting_launch = false;

int count_active_balls() {
    int count = 0;
    for (const BallState& ball : balls) if (ball.active) ++count;
    return count;
}

lv_obj_t* rect(lv_obj_t* parent, int x, int y, int w, int h, uint32_t color, int radius = 2) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

void show_overlay(const char* title, const char* subtitle) {
    if (!overlay || !hint) return;
    lv_label_set_text(overlay, title);
    lv_label_set_text(hint, subtitle);
    lv_obj_set_hidden(overlay, false);
    lv_obj_set_hidden(hint, false);
}

void hide_overlay() {
    if (overlay) lv_obj_set_hidden(overlay, true);
    if (hint) lv_obj_set_hidden(hint, true);
}

void update_score() {
    if (score_label)
        lv_label_set_text_fmt(score_label, "ОЧКИ %d  РЕКОРД %d  ЖИЗНИ %d  %d/20",
                              score, best_score, lives, level);
}

void set_ball_visible(int i, bool visible) {
    balls[i].active = visible;
    if (balls[i].obj) lv_obj_set_hidden(balls[i].obj, !visible);
}

void place_ball(int i) {
    if (balls[i].obj) lv_obj_set_pos(balls[i].obj, (int)balls[i].x, (int)balls[i].y);
}

void hide_bonus() {
    bonus_active = false;
    if (bonus) lv_obj_set_hidden(bonus, true);
    if (bonus_text) lv_obj_set_hidden(bonus_text, true);
}

void position_bonus() {
    lv_obj_set_pos(bonus, (int)bonus_x, (int)bonus_y);
    lv_obj_set_pos(bonus_text, (int)bonus_x + 2, (int)bonus_y + 1);
}

void load_level() {
    remaining = 0;
    const uint8_t* mask = LEVELS[level - 1];
    const unsigned tint = (unsigned)(level - 1) % BRICK_ROWS;
    for (int r = 0; r < BRICK_ROWS; ++r) {
        for (int c = 0; c < BRICK_COLS; ++c) {
            const bool on = mask[r] & (1u << (7 - c));
            lv_obj_set_hidden(bricks[r][c], !on);
            if (on) {
                ++remaining;
                // Rotate the palette each level so new patterns look distinct.
                const uint32_t color = ROW_COLORS[(r + tint) % BRICK_ROWS];
                lv_obj_set_style_bg_color(bricks[r][c], lv_color_hex(color), 0);
            }
        }
    }
}

void prepare_serve() {
    for (int i = 0; i < MAX_BALLS; ++i) set_ball_visible(i, i == 0);
    ball_count = 1;
    balls[0].x = paddle_x + (PADDLE_W - BALL) * 0.5f;
    balls[0].y = PADDLE_Y - BALL - 1;
    const float speed_x = 2.1f + (level - 1) * 0.045f;
    balls[0].vx = speed_x;
    balls[0].vy = -sqrtf(12.0f - speed_x * speed_x);
    place_ball(0);
    waiting_launch = true;
    lv_timer_pause(timer);
}

void reset_game() {
    score = 0;
    lives = 3;
    level = 1;
    paddle_x = (W - PADDLE_W) / 2;
    lv_obj_set_pos(paddle, paddle_x, PADDLE_Y);
    hide_bonus();
    load_level();
    prepare_serve();
    update_score();
    state = PLAYING;
    show_overlay("BREAKOUT", "← → платформа   OK — запуск");
}

void finish(bool won) {
    if (score > best_score) {
        best_score = score;
        game_record_save("breakout", best_score);
        update_score();
    }
    state = won ? WON : OVER;
    waiting_launch = false;
    lv_timer_pause(timer);
    show_overlay(won ? "ПОБЕДА!" : "ИГРА ОКОНЧЕНА", "OK — сыграть ещё");
}

void spawn_bonus(float x, float y) {
    if (bonus_active) return;
    bonus_active = true;
    bonus_x = x + (BALL - BONUS_W) * 0.5f;
    bonus_y = y;
    lv_obj_set_hidden(bonus, false);
    lv_obj_set_hidden(bonus_text, false);
    position_bonus();
}

void duplicate_balls() {
    const int original_count = count_active_balls();
    if (original_count >= MAX_BALLS) { ball_count = original_count; return; }
    const int desired = min(MAX_BALLS, original_count * 2);
    bool sources[MAX_BALLS] = {};
    for (int i = 0; i < MAX_BALLS; ++i) sources[i] = balls[i].active;

    for (int i = 0; i < MAX_BALLS && count_active_balls() < desired; ++i) {
        if (!sources[i]) continue;
        int free_slot = -1;
        for (int n = 0; n < MAX_BALLS; ++n) {
            if (!balls[n].active) { free_slot = n; break; }
        }
        if (free_slot < 0) break;
        BallState& source = balls[i];
        BallState& copy = balls[free_slot];
        copy.x = source.x;
        copy.y = source.y;
        copy.vx = -source.vx;
        if (fabsf(copy.vx) < 0.7f) copy.vx = (free_slot & 1) ? 1.4f : -1.4f;
        copy.vy = source.vy;
        set_ball_visible(free_slot, true);
        place_ball(free_slot);
    }
    ball_count = count_active_balls();
}

void catch_bonus() {
    duplicate_balls();
    hide_bonus();
}

void lose_ball(int i) {
    if (!balls[i].active) return;
    set_ball_visible(i, false);
    ball_count = count_active_balls();
    if (ball_count > 0) return;

    --lives;
    update_score();
    if (lives <= 0) { finish(false); return; }
    prepare_serve();
    show_overlay("ЕЩЁ ПОПЫТКА", "← → платформа   OK — запуск");
}

void next_level() {
    if (level >= LEVEL_COUNT) { finish(true); return; }
    ++level;
    hide_bonus();
    load_level();
    prepare_serve();
    update_score();
    char title[24];
    snprintf(title, sizeof(title), "УРОВЕНЬ %d / 20", level);
    show_overlay(title, "← → платформа   OK — запуск");
}

void move_ball(int i) {
    BallState& b = balls[i];
    if (!b.active) return;
    float nx = b.x + b.vx;
    float ny = b.y + b.vy;

    if (nx <= 3) { nx = 3; b.vx = fabsf(b.vx); }
    if (nx + BALL >= W - 3) { nx = W - BALL - 3; b.vx = -fabsf(b.vx); }
    if (ny <= 32) { ny = 32; b.vy = fabsf(b.vy); }

    // Only bounce when the ball crosses the paddle's top edge from above.
    // This prevents a side scrape at the bottom from trapping it below the paddle.
    const bool crosses_paddle_top = b.vy > 0 && b.y + BALL <= PADDLE_Y &&
                                    ny + BALL >= PADDLE_Y;
    const bool overlaps_paddle = nx + BALL > paddle_x && nx < paddle_x + PADDLE_W;
    if (crosses_paddle_top && overlaps_paddle) {
        ny = PADDLE_Y - BALL - 1;
        const float hit = ((nx + BALL * 0.5f) - (paddle_x + PADDLE_W * 0.5f)) /
                          (PADDLE_W * 0.5f);
        b.vx = hit * 3.35f;
        b.vy = -sqrtf(12.0f - b.vx * b.vx);
    }

    bool hit_brick = false;
    for (int r = 0; r < BRICK_ROWS && !hit_brick; ++r) {
        for (int c = 0; c < BRICK_COLS; ++c) {
            lv_obj_t* brick = bricks[r][c];
            if (lv_obj_has_flag(brick, LV_OBJ_FLAG_HIDDEN)) continue;
            const int bx = BRICK_X + c * (BRICK_W + BRICK_GAP);
            const int by = BRICK_Y + r * (BRICK_H + BRICK_GAP);
            if (nx + BALL > bx && nx < bx + BRICK_W && ny + BALL > by && ny < by + BRICK_H) {
                lv_obj_set_hidden(brick, true);
                b.vy = -b.vy;
                score += (BRICK_ROWS - r) * 10 * level;
                --remaining;
                update_score();
                if (!bonus_active && random(0, 9) == 0) spawn_bonus(nx, ny + BALL);
                hit_brick = true;
                break;
            }
        }
    }

    // Check the bottom by the ball's lower edge. A ball can never remain
    // off-screen even if it just missed the platform at its corner.
    if (ny + BALL >= H) {
        lose_ball(i);
        return;
    }
    b.x = nx;
    b.y = ny;
    place_ball(i);
}

void tick(lv_timer_t*) {
    if (state != PLAYING || waiting_launch) return;

    if (bonus_active) {
        bonus_y += 2.0f;
        position_bonus();
        const bool caught = bonus_y + BONUS_H >= PADDLE_Y && bonus_y <= PADDLE_Y + PADDLE_H &&
                            bonus_x + BONUS_W > paddle_x && bonus_x < paddle_x + PADDLE_W;
        if (caught) catch_bonus();
        else if (bonus_y > H) hide_bonus();
    }

    for (int i = 0; i < MAX_BALLS; ++i) move_ball(i);
    if (state != PLAYING) return;
    ball_count = count_active_balls();
    // Last-resort recovery: no hidden/inactive ball set can leave the round
    // running forever without a ball on screen.
    if (ball_count == 0) {
        --lives;
        update_score();
        if (lives <= 0) { finish(false); return; }
        prepare_serve();
        show_overlay("ЕЩЁ ПОПЫТКА", "← → платформа   OK — запуск");
        return;
    }
    if (remaining == 0) next_level();
}
} // namespace

void breakout_game_open(lv_obj_t* parent) {
    best_score = game_record_load("breakout");
    board = rect(parent, 0, 0, W, H, 0x07131F, 0);
    lv_obj_move_background(board);

    score_label = lv_label_create(parent);
    lv_obj_set_style_text_color(score_label, theme_color_text(), 0);
    lv_obj_set_style_text_font(score_label, &lv_font_cyr_12, 0);
    lv_obj_align(score_label, LV_ALIGN_TOP_MID, 0, 7);

    for (int r = 0; r < BRICK_ROWS; ++r) {
        for (int c = 0; c < BRICK_COLS; ++c) {
            bricks[r][c] = rect(parent, BRICK_X + c * (BRICK_W + BRICK_GAP),
                BRICK_Y + r * (BRICK_H + BRICK_GAP), BRICK_W, BRICK_H, ROW_COLORS[r]);
        }
    }
    paddle = rect(parent, (W - PADDLE_W) / 2, PADDLE_Y, PADDLE_W, PADDLE_H, 0x56D9FF, 4);
    for (int i = 0; i < MAX_BALLS; ++i) {
        balls[i].obj = rect(parent, (W - BALL) / 2, PADDLE_Y - BALL - 1, BALL, BALL, 0xFFFFFF, 4);
        set_ball_visible(i, i == 0);
    }

    bonus = rect(parent, 0, 0, BONUS_W, BONUS_H, 0xBB78FF, 7);
    bonus_text = lv_label_create(parent);
    lv_label_set_text(bonus_text, "×2");
    lv_obj_set_style_text_color(bonus_text, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(bonus_text, &lv_font_cyr_10, 0);
    lv_obj_set_width(bonus_text, BONUS_W - 4);
    lv_obj_set_style_text_align(bonus_text, LV_TEXT_ALIGN_CENTER, 0);
    hide_bonus();

    overlay = lv_label_create(parent);
    lv_obj_set_style_text_color(overlay, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(overlay, &lv_font_cyr_20, 0);
    lv_obj_set_style_text_align(overlay, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(overlay, LV_ALIGN_CENTER, 0, -4);
    hint = lv_label_create(parent);
    lv_obj_set_style_text_color(hint, theme_color_text_muted(), 0);
    lv_obj_set_style_text_font(hint, &lv_font_cyr_12, 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 28);

    timer = lv_timer_create(tick, 16, nullptr);
    reset_game();
    show_overlay("BREAKOUT", "OK — начать   ← → двигать платформу");
}

void breakout_game_close() {
    if (timer) { lv_timer_del(timer); timer = nullptr; }
    board = paddle = score_label = overlay = hint = bonus = bonus_text = nullptr;
    for (auto& row : bricks) for (auto& brick : row) brick = nullptr;
    for (auto& ball : balls) ball.obj = nullptr;
    state = MENU;
}

void breakout_game_button(int button, int event) {
    if (event != BTN_EVENT_CLICKED) return;
    if (button == BTN_ID_LEFT) {
        paddle_x = max(4, paddle_x - 14);
        lv_obj_set_x(paddle, paddle_x);
        if (waiting_launch && balls[0].active) {
            balls[0].x = paddle_x + (PADDLE_W - BALL) * 0.5f;
            place_ball(0);
        }
    } else if (button == BTN_ID_RIGHT) {
        paddle_x = min(W - PADDLE_W - 4, paddle_x + 14);
        lv_obj_set_x(paddle, paddle_x);
        if (waiting_launch && balls[0].active) {
            balls[0].x = paddle_x + (PADDLE_W - BALL) * 0.5f;
            place_ball(0);
        }
    } else if (button == BTN_ID_OK) {
        if (state == OVER || state == WON || state == MENU) reset_game();
        waiting_launch = false;
        hide_overlay();
        lv_timer_resume(timer);
    }
}
