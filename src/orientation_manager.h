#pragma once

#include <stdint.h>
#include <stdbool.h>

enum ScreenOrientation {
    ORIENT_0 = 0,    // Normal upright (USB port at bottom)
    ORIENT_90 = 1,   // Right surface resting (90 deg CW, USB port on left)
    ORIENT_180 = 2,  // Top surface resting (180 deg, USB port at top)
    ORIENT_270 = 3   // Left surface resting (270 deg CW, USB port on right)
};

// Initialize QMI8658 accelerometer and orientation manager
bool orientation_init();

// Non-blocking tick called from UI loop (20 Hz)
void orientation_tick();

// Current active orientation
ScreenOrientation orientation_get_current();
