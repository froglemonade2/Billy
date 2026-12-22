#pragma once

#include <pebble.h>

// Lets the user set a timer with the buttons when the phone isn't there to hear them.
// If close_app_after is set, Billy closes as soon as the timer is running.
void offline_timer_window_push(bool close_app_after);
