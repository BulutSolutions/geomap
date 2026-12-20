#pragma once

struct BoardProfile {
    int screen_size;
    int col_offset;
    bool touch_mirror_x;
    bool touch_mirror_y;
    const char* ota_board_type;
};

extern BoardProfile g_board;

// Never blocks: a missing or invalid saved profile falls back to square216.
void board_profile_load();
