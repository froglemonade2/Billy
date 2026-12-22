// Sets a timer with the buttons, for when the phone isn't connected and Billy can't listen.
// Up and Down change the selected field (hold to go faster), Select moves on and starts the timer
// from the last field, and Back steps back a field or leaves.

#include "offline_timer_window.h"
#include "manager.h"
#include "../util/fonts.h"
#include "../util/style.h"
#include "../util/result_window.h"
#include "../util/persist_keys.h"
#include "../util/memory/malloc.h"
#include "../util/memory/sdk.h"

#define FIELD_COUNT 3
#define DEFAULT_DURATION_S (5 * 60)
#define REPEAT_INTERVAL_MS 100

typedef struct {
  Window *window;
  Layer *fields_layer;
  TextLayer *title_layer;
  TextLayer *hint_layer;
  int values[FIELD_COUNT]; // hours, minutes, seconds
  int selected;
  bool close_app_after;
} OfflineTimerWindow;

static const int s_field_max[FIELD_COUNT] = {23, 59, 59};

static void prv_load(Window *window);
static void prv_unload(Window *window);
static void prv_click_config(void *context);

void offline_timer_window_push(bool close_app_after) {
  OfflineTimerWindow *otw = bmalloc(sizeof(OfflineTimerWindow));
  memset(otw, 0, sizeof(OfflineTimerWindow));
  otw->close_app_after = close_app_after;
  int duration = persist_exists(PERSIST_KEY_OFFLINE_TIMER_DURATION)
                     ? persist_read_int(PERSIST_KEY_OFFLINE_TIMER_DURATION) : DEFAULT_DURATION_S;
  if (duration <= 0 || duration >= 24 * 3600) {
    duration = DEFAULT_DURATION_S;
  }
  otw->values[0] = duration / 3600;
  otw->values[1] = (duration % 3600) / 60;
  otw->values[2] = duration % 60;
  otw->window = bwindow_create();
  window_set_user_data(otw->window, otw);
  window_set_click_config_provider_with_context(otw->window, prv_click_config, otw);
  window_set_window_handlers(otw->window, (WindowHandlers) {
    .load = prv_load,
    .unload = prv_unload,
  });
  window_stack_push(otw->window, true);
}

static GRect prv_field_rect(GRect bounds, int field, int16_t field_w, int16_t field_h, int16_t gap) {
  const int16_t total_w = field_w * FIELD_COUNT + gap * (FIELD_COUNT - 1);
  const int16_t x = (bounds.size.w - total_w) / 2 + field * (field_w + gap);
  return GRect(x, (bounds.size.h - field_h) / 2, field_w, field_h);
}

static void prv_fields_update(Layer *layer, GContext *ctx) {
  OfflineTimerWindow *otw = *(OfflineTimerWindow **)layer_get_data(layer);
  const GRect bounds = layer_get_bounds(layer);
  const FontsConfig *fonts = fonts_get_config();
  GFont font = fonts_get_system_font(PBL_IF_ROUND_ELSE(FONT_KEY_LECO_36_BOLD_NUMBERS, FONT_KEY_LECO_32_BOLD_NUMBERS));
  const int16_t field_w = PBL_IF_ROUND_ELSE(56, 50);
  const int16_t field_h = PBL_IF_ROUND_ELSE(50, 44);
  const int16_t gap = 14;
  (void)fonts;
  for (int i = 0; i < FIELD_COUNT; ++i) {
    GRect rect = prv_field_rect(bounds, i, field_w, field_h, gap);
    const bool selected = (i == otw->selected);
    if (selected) {
      graphics_context_set_fill_color(ctx, GColorBlack);
      graphics_fill_rect(ctx, rect, 6, GCornersAll);
    }
    char text[4];
    snprintf(text, sizeof(text), "%02d", otw->values[i]);
    graphics_context_set_text_color(ctx, selected ? GColorWhite : GColorBlack);
    GRect text_rect = GRect(rect.origin.x, rect.origin.y + (field_h - 36) / 2 - 2, field_w, field_h);
    graphics_draw_text(ctx, text, font, text_rect, GTextOverflowModeFill, GTextAlignmentCenter, NULL);
    if (i < FIELD_COUNT - 1) {
      graphics_context_set_text_color(ctx, GColorBlack);
      GRect colon = GRect(rect.origin.x + field_w, text_rect.origin.y, gap, field_h);
      graphics_draw_text(ctx, ":", font, colon, GTextOverflowModeFill, GTextAlignmentCenter, NULL);
    }
  }
}

static void prv_update_hint(OfflineTimerWindow *otw) {
  static const char *hints[FIELD_COUNT] = {"Hours", "Minutes", "Seconds"};
  text_layer_set_text(otw->hint_layer, hints[otw->selected]);
  layer_mark_dirty(otw->fields_layer);
}

static void prv_load(Window *window) {
  OfflineTimerWindow *otw = window_get_user_data(window);
  Layer *root = window_get_root_layer(window);
  const GRect bounds = layer_get_bounds(root);
  const FontsConfig *fonts = fonts_get_config();
  window_set_background_color(window, BRANDED_BACKGROUND_COLOUR);

  const int16_t title_y = PBL_IF_ROUND_ELSE(30, 8);
  otw->title_layer = btext_layer_create(GRect(ROUND_TEXT_INSET, title_y, bounds.size.w - ROUND_TEXT_INSET * 2, 60));
  text_layer_set_background_color(otw->title_layer, GColorClear);
  text_layer_set_font(otw->title_layer, fonts->small_font);
  text_layer_set_text_alignment(otw->title_layer, GTextAlignmentCenter);
  text_layer_set_text(otw->title_layer, "Phone not connected.\nSet a timer:");
  layer_add_child(root, text_layer_get_layer(otw->title_layer));

  otw->fields_layer = blayer_create_with_data(bounds, sizeof(OfflineTimerWindow *));
  *(OfflineTimerWindow **)layer_get_data(otw->fields_layer) = otw;
  layer_set_update_proc(otw->fields_layer, prv_fields_update);
  layer_add_child(root, otw->fields_layer);

  const int16_t hint_y = bounds.size.h / 2 + PBL_IF_ROUND_ELSE(30, 26);
  otw->hint_layer = btext_layer_create(GRect(0, hint_y, bounds.size.w, 30));
  text_layer_set_background_color(otw->hint_layer, GColorClear);
  text_layer_set_font(otw->hint_layer, fonts->small_font);
  text_layer_set_text_alignment(otw->hint_layer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(otw->hint_layer));

  // Start on minutes, the field people change most.
  otw->selected = 1;
  prv_update_hint(otw);
}

static void prv_unload(Window *window) {
  OfflineTimerWindow *otw = window_get_user_data(window);
  text_layer_destroy(otw->title_layer);
  text_layer_destroy(otw->hint_layer);
  layer_destroy(otw->fields_layer);
  window_destroy(window);
  free(otw);
}

static void prv_change(OfflineTimerWindow *otw, int delta) {
  const int max = s_field_max[otw->selected];
  int value = otw->values[otw->selected] + delta;
  if (value > max) {
    value = 0;
  } else if (value < 0) {
    value = max;
  }
  otw->values[otw->selected] = value;
  layer_mark_dirty(otw->fields_layer);
}

static void prv_up(ClickRecognizerRef recognizer, void *context) {
  prv_change(context, 1);
}

static void prv_down(ClickRecognizerRef recognizer, void *context) {
  prv_change(context, -1);
}

static void prv_start(OfflineTimerWindow *otw) {
  const int duration = otw->values[0] * 3600 + otw->values[1] * 60 + otw->values[2];
  if (duration <= 0) {
    vibes_short_pulse();
    otw->selected = 1;
    prv_update_hint(otw);
    return;
  }
  persist_write_int(PERSIST_KEY_OFFLINE_TIMER_DURATION, duration);
  const int result = alarm_manager_add_alarm(time(NULL) + duration, true, NULL, false);
  if (result != S_SUCCESS) {
    result_window_push("Failed", "Couldn't set the timer.",
                       bgdraw_command_image_create_with_resource(RESOURCE_ID_FAILED_PONY), GColorSunsetOrange);
    window_stack_remove(otw->window, false);
    return;
  }
  if (otw->close_app_after) {
    // Quick launch with a timeout: the system shows the running timer, so get out of the way.
    window_stack_pop_all(true);
    return;
  }
  char text[40];
  if (otw->values[0] > 0) {
    snprintf(text, sizeof(text), "Running for %d:%02d:%02d", otw->values[0], otw->values[1], otw->values[2]);
  } else {
    snprintf(text, sizeof(text), "Running for %d:%02d", otw->values[1], otw->values[2]);
  }
  result_window_push_bitmap("Timer set", text, bgbitmap_create_with_resource(RESOURCE_ID_SLEEPING_PONY),
                            BRANDED_BACKGROUND_COLOUR);
  window_stack_remove(otw->window, false);
}

static void prv_select(ClickRecognizerRef recognizer, void *context) {
  OfflineTimerWindow *otw = context;
  if (otw->selected < FIELD_COUNT - 1) {
    otw->selected++;
    prv_update_hint(otw);
    return;
  }
  prv_start(otw);
}

// Holding Select starts the timer from any field.
static void prv_select_long(ClickRecognizerRef recognizer, void *context) {
  prv_start(context);
}

static void prv_back(ClickRecognizerRef recognizer, void *context) {
  OfflineTimerWindow *otw = context;
  if (otw->selected > 0) {
    otw->selected--;
    prv_update_hint(otw);
    return;
  }
  window_stack_remove(otw->window, true);
}

static void prv_click_config(void *context) {
  window_single_repeating_click_subscribe(BUTTON_ID_UP, REPEAT_INTERVAL_MS, prv_up);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, REPEAT_INTERVAL_MS, prv_down);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_select);
  window_long_click_subscribe(BUTTON_ID_SELECT, 500, prv_select_long, NULL);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_back);
}
