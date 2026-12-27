#pragma once
#include <Preferences.h>

inline int game_record_load(const char* game) {
    Preferences prefs;
    if (!prefs.begin(game, true)) return 0;
    const int value = prefs.getInt("best", 0);
    prefs.end();
    return value;
}

inline void game_record_save(const char* game, int score) {
    Preferences prefs;
    if (!prefs.begin(game, false)) return;
    prefs.putInt("best", score);
    prefs.end();
}
