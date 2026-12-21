/*
 * Copyright 2025 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "manager.h"
#include "../converse/conversation_manager.h"
#include "../util/persist_keys.h"
#include "../util/memory/malloc.h"
#include "../util/logging.h"

#include "alarm_window.h"

#include <pebble-events/pebble-events.h>
#include <pebble.h>

struct Alarm {
  time_t scheduled_time;
  WakeupId wakeup_id; // NO_WAKEUP_ID while the alarm runs as a live timer.
  uint8_t live_key;   // Live timer key, or 0 if the alarm uses a wakeup.
  uint32_t duration_s; // How long the timer was first set for, so it can be restarted. 0 for alarms.
  char *name;
  bool is_timer; // what's the difference between an alarm and a timer? the user's intention.
};

struct AlarmManager {
  Alarm *pending_alarms;
  uint8_t pending_alarm_count;
  EventHandle app_message_handle;
};

AlarmManager s_manager;

static void prv_load_alarms();
static void prv_save_alarms();
static void prv_remove_alarm(int to_remove);
static void prv_handle_app_message_inbox_received(DictionaryIterator *iterator, void *context);
static void prv_send_alarm_response(StatusCode response);
static void prv_wakeup_handler(WakeupId wakeup_id, int32_t cookie);
static bool prv_try_start_live(Alarm *alarm);
static void prv_stop_alarm(Alarm *alarm);
static void prv_promote_to_live();
static void prv_insert_alarm(Alarm *alarm);
static void prv_park_finished(const Alarm *alarm);
static bool prv_adopt_parked();

#define MAX_ALARMS 8
#define ALARM_NAME_SIZE 32
#define NO_WAKEUP_ID ((WakeupId)-1)

// Alarms and timers both run as live timers when the firmware has them (SDK revision 122): the
// timer sits on the timeline, ticks in Timeline Peek, and the system pops it up when it is due,
// even if Billy is closed. "Open App" on the popup launches Billy with the timer's key, which
// brings up Billy's alarm screen to snooze. An alarm more than a day away, or beyond the
// firmware's per-app limit, falls back to a wakeup, and becomes a live timer once it fits.
#if defined(LIVE_TIMER_MAX_PER_APP)
#define BILLY_LIVE_TIMERS 1
#else
#define BILLY_LIVE_TIMERS 0
#endif

// An alarm the system already popped up, kept until we know whether the user opened Billy from it.
static Alarm s_finished_live_alarm;
static bool s_has_finished_live_alarm;
// The alarm that last became a live timer, which may not be in the list yet while it is added.
static time_t s_last_live_time;

// Live timers that went off and whose popup may still be snoozed or restarted by the user, which the
// system does without Billy. They leave Billy's list when they go off, and come back if the timer
// runs again under the same key.
typedef struct {
  uint8_t live_key; // 0 = empty slot
  bool is_timer;
  uint32_t duration_s;
  char name[ALARM_NAME_SIZE];
} ParkedAlarm;
#if BILLY_LIVE_TIMERS
#define MAX_PARKED LIVE_TIMER_MAX_PER_APP
#else
#define MAX_PARKED 1
#endif
static ParkedAlarm s_parked[MAX_PARKED];
// How often to look at parked timers while Billy is open, to pick up a snooze from the popup.
#define PARKED_POLL_S 5

// Drops live alarms from the list once the system has popped them up while Billy is open.
static AppTimer *s_live_expiry_timer;
static void prv_schedule_live_expiry();

void alarm_manager_init() {
  wakeup_service_subscribe(prv_wakeup_handler);
  s_manager.pending_alarms = NULL;
  s_manager.pending_alarm_count = 0;
  s_manager.app_message_handle = events_app_message_register_inbox_received(prv_handle_app_message_inbox_received, NULL);
  prv_load_alarms();
  if (prv_adopt_parked()) {
    prv_save_alarms();
  }
  prv_promote_to_live();
  prv_schedule_live_expiry();
}

// Adds a heap-allocated alarm to the list, keeping it sorted by time. Takes ownership of it.
static void prv_insert_alarm(Alarm *alarm) {
  ++s_manager.pending_alarm_count;
  if (s_manager.pending_alarm_count == 1) {
    s_manager.pending_alarms = alarm;
  } else {
    // Insert the new alarm in order, so the expiry time is always ascending.
    Alarm *new_alarms = bmalloc(sizeof(Alarm) * s_manager.pending_alarm_count);
    int i = 0;
    for (; i < s_manager.pending_alarm_count - 1; ++i) {
      if (s_manager.pending_alarms[i].scheduled_time < alarm->scheduled_time) {
        new_alarms[i] = s_manager.pending_alarms[i];
      } else {
        new_alarms[i] = *alarm;
        for (int j = i; j < s_manager.pending_alarm_count - 1; ++j) {
          new_alarms[j+1] = s_manager.pending_alarms[j];
        }
        break;
      }
    }
    if (i == s_manager.pending_alarm_count - 1) {
      new_alarms[i] = *alarm;
    }
    free(s_manager.pending_alarms);
    s_manager.pending_alarms = new_alarms;
    free(alarm);
  }
}

static int prv_schedule_wakeup(time_t when) {
  WakeupId id = wakeup_schedule(when, when, true);
  BOBBY_LOG(APP_LOG_LEVEL_INFO, "wakeup_schedule(%d, %d, true) -> %d", (int)when, (int)when, (int)id);
  if (id == E_RANGE) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Scheduling alarm failed: E_RANGE (there's another event already scheduled then)");
    return id;
  }
  if (id == E_INVALID_ARGUMENT) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Scheduling alarm failed: E_INVALID_ARGUMENT (the time is in the past)");
    return id;
  }
  if (id == E_OUT_OF_RESOURCES) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Scheduling alarm failed: E_OUT_OF_RESOURCES (already eight alarms scheduled)");
    return id;
  }
  if (id < 0) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Scheduling alarm failed: %d (Pebble internal error)", (int)id);
    return id;
  }
  return id;
}

int alarm_manager_add_alarm(time_t when, bool is_timer, char* name, bool conversational) {
  const time_t now = time(NULL);
  const uint32_t duration_s = (is_timer && when > now) ? (uint32_t)(when - now) : 0;
  return alarm_manager_add_alarm_with_duration(when, is_timer, name, conversational, duration_s);
}

int alarm_manager_add_alarm_with_duration(time_t when, bool is_timer, char* name, bool conversational,
                                          uint32_t duration_s) {
  if (s_manager.pending_alarm_count >= MAX_ALARMS) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Not scheduling alarm because MAX_ALARMS (%d) was already reached.", MAX_ALARMS);
    return E_OUT_OF_RESOURCES;
  }
  Alarm* alarm = bmalloc(sizeof(Alarm));
  alarm->scheduled_time = when;
  alarm->is_timer = is_timer;
  alarm->wakeup_id = NO_WAKEUP_ID;
  alarm->live_key = 0;
  alarm->duration_s = is_timer ? duration_s : 0;
  alarm->name = NULL;
  size_t name_len = 0;
  if (name) {
    name_len = strlen(name);
    if (name_len > 0) {
      alarm->name = bmalloc(name_len + 1);
      strncpy(alarm->name, name, name_len + 1);
    }
  }

  if (!prv_try_start_live(alarm)) {
    int id = prv_schedule_wakeup(when);
    if (id < 0) {
      if (alarm->name) {
        free(alarm->name);
      }
      free(alarm);
      return id;
    }
    alarm->wakeup_id = id;
  }

  if (conversational && conversation_manager_get_current()) {
    ConversationManager *conversation_manager = conversation_manager_get_current();
    if (alarm->is_timer) {
      // For timers, instead of the standard action item, we add a countdown widget.
      ConversationWidget widget = {
        .type = ConversationWidgetTypeTimer,
        .locally_created = true,
        .widget = {
          .timer = {
            .target_time = alarm->scheduled_time,
          }
        }
      };
      if (alarm->name) {
        widget.widget.timer.name = bmalloc(name_len + 1);
        strncpy(widget.widget.timer.name, alarm->name, name_len + 1);
      }
      conversation_manager_add_widget(conversation_manager, &widget);
    } else {
      ConversationAction action = {
        .type = ConversationActionTypeSetAlarm,
        .action = {
          .set_alarm = {
            .time = alarm->scheduled_time,
            .is_timer = alarm->is_timer,
            .deleted = false,
            .name = NULL,
          }
        }
      };
      if (name) {
        action.action.set_alarm.name = bmalloc(name_len + 1);
        strncpy(action.action.set_alarm.name, name, name_len + 1);
      }
      conversation_manager_add_action(conversation_manager, &action);
    }
  }

  prv_insert_alarm(alarm);
  prv_save_alarms();
  return 0;
}

int alarm_manager_cancel_alarm(time_t when, bool is_timer) {
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    Alarm* alarm = &s_manager.pending_alarms[i];
    if (alarm->scheduled_time == when) {
      prv_remove_alarm(i);
      prv_save_alarms();
      // A live timer key may have freed up for an alarm that waits on a wakeup.
      prv_promote_to_live();
      return 0;
    }
  }
  return E_INVALID_ARGUMENT;
}

Alarm* alarm_manager_get_alarm(int index) {
  return &s_manager.pending_alarms[index];
}

int alarm_manager_get_alarm_count() {
  return s_manager.pending_alarm_count;
}

#if BILLY_LIVE_TIMERS
static LiveTimerStyle prv_live_style(bool is_timer) {
  LiveTimerStyle style = LIVE_TIMER_STYLE_DEFAULT;
  style.text_size = LiveTimerTextLarge;
  if (is_timer) {
    style.background_color = PBL_IF_COLOR_ELSE(GColorVividCerulean, GColorClear);
    style.text_color = PBL_IF_COLOR_ELSE(GColorBlack, GColorClear);
    style.digits = LiveTimerDigitsLarge;
    style.vibe = LiveTimerVibeDouble;
  } else {
    style.background_color = PBL_IF_COLOR_ELSE(GColorOrange, GColorClear);
    style.text_color = PBL_IF_COLOR_ELSE(GColorBlack, GColorClear);
    style.digits = LiveTimerDigitsMedium;
    style.vibe = LiveTimerVibeInsistent;
  }
#if defined(LIVE_TIMER_DEFAULT_SNOOZE_S)
  // The popup's Snooze waits this long; Restart runs the timer again for its full length.
  style.snooze_s = is_timer ? 60 : 600;
#endif
#if defined(LIVE_TIMER_FINISH_TEXT_SIZE)
  // The popup says "Timer done" unless told otherwise.
  strncpy(style.finish_text, is_timer ? "Time's up!" : "Alarm!", sizeof(style.finish_text) - 1);
#endif
  return style;
}

static void prv_live_title(const Alarm *alarm, char *buffer, size_t size) {
  if (alarm->name) {
    strncpy(buffer, alarm->name, size);
    buffer[size - 1] = '\0';
  } else if (alarm->is_timer) {
    strncpy(buffer, "Timer", size);
  } else {
    // An alarm counts down too, so name it by the time it goes off.
    time_t when = alarm->scheduled_time;
    char time_text[8];
    strftime(time_text, sizeof(time_text), clock_is_24h_style() ? "%H:%M" : "%l:%M", localtime(&when));
    char *start = time_text;
    while (*start == ' ') {
      ++start;
    }
    snprintf(buffer, size, "Alarm %s", start);
  }
}

static uint8_t prv_free_live_key() {
  for (uint8_t key = 1; key <= LIVE_TIMER_MAX_PER_APP; ++key) {
    bool used = false;
    for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
      if (s_manager.pending_alarms[i].live_key == key) {
        used = true;
        break;
      }
    }
    for (int i = 0; i < MAX_PARKED; ++i) {
      if (s_parked[i].live_key == key) {
        used = true;
      }
    }
    if (!used) {
      return key;
    }
  }
  return 0;
}
#endif

// Runs the alarm as a live timer if the firmware has them, it is due within a day and a key is
// free. Returns whether it now runs as one.
static bool prv_try_start_live(Alarm *alarm) {
#if BILLY_LIVE_TIMERS
  const time_t now = time(NULL);
  if (alarm->scheduled_time <= now || alarm->scheduled_time - now > LIVE_TIMER_MAX_DURATION_S) {
    return false;
  }
  const uint8_t key = prv_free_live_key();
  if (key == 0) {
    return false;
  }
  char title[ALARM_NAME_SIZE + 8];
  prv_live_title(alarm, title, sizeof(title));
  const LiveTimerStyle style = prv_live_style(alarm->is_timer);
  const status_t rv = live_timer_start(key, title, LiveTimerModeCountdown,
                                       (uint32_t)(alarm->scheduled_time - now), &style);
  BOBBY_LOG(APP_LOG_LEVEL_INFO, "live_timer_start(%d, %d s) -> %d", key, (int)(alarm->scheduled_time - now), (int)rv);
  if (rv != S_SUCCESS) {
    return false;
  }
  alarm->live_key = key;
  alarm->wakeup_id = NO_WAKEUP_ID;
  s_last_live_time = alarm->scheduled_time;
  return true;
#else
  return false;
#endif
}

static void prv_stop_alarm(Alarm *alarm) {
#if BILLY_LIVE_TIMERS
  if (alarm->live_key) {
    live_timer_cancel(alarm->live_key);
    return;
  }
#endif
  wakeup_cancel(alarm->wakeup_id);
}

// Moves alarms that waited on a wakeup onto live timers once they are due within a day.
static void prv_promote_to_live() {
#if BILLY_LIVE_TIMERS
  bool changed = false;
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    Alarm *alarm = &s_manager.pending_alarms[i];
    if (alarm->live_key) {
      continue;
    }
    const WakeupId wakeup_id = alarm->wakeup_id;
    if (prv_try_start_live(alarm)) {
      wakeup_cancel(wakeup_id);
      changed = true;
    }
  }
  if (changed) {
    prv_save_alarms();
  }
#endif
}

static void prv_live_expiry_callback(void *context) {
  s_live_expiry_timer = NULL;
  const time_t now = time(NULL);
  bool changed = false;
  for (int i = s_manager.pending_alarm_count - 1; i >= 0; --i) {
    Alarm *alarm = &s_manager.pending_alarms[i];
    if (alarm->live_key && alarm->scheduled_time <= now) {
      // The system is showing its finish popup now, so leave the timer itself alone and only
      // drop it from Billy's list. It stays parked in case the popup snoozes or restarts it.
      prv_park_finished(alarm);
      alarm->live_key = 0;
      alarm->wakeup_id = NO_WAKEUP_ID;
      prv_remove_alarm(i);
      changed = true;
    }
  }
  if (prv_adopt_parked()) {
    changed = true;
  }
  if (changed) {
    prv_save_alarms();
    prv_promote_to_live();
  }
  prv_schedule_live_expiry();
}

static void prv_schedule_live_expiry() {
#if BILLY_LIVE_TIMERS
  if (s_live_expiry_timer) {
    app_timer_cancel(s_live_expiry_timer);
    s_live_expiry_timer = NULL;
  }
  const time_t now = time(NULL);
  time_t wait_s = -1;
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    Alarm *alarm = &s_manager.pending_alarms[i];
    if (alarm->live_key) {
      // The list is sorted by time, so this is the next one due.
      wait_s = alarm->scheduled_time > now ? alarm->scheduled_time - now : 0;
      break;
    }
  }
  for (int i = 0; i < MAX_PARKED; ++i) {
    if (s_parked[i].live_key && (wait_s < 0 || wait_s > PARKED_POLL_S)) {
      wait_s = PARKED_POLL_S;
    }
  }
  if (wait_s >= 0) {
    s_live_expiry_timer = app_timer_register((uint32_t)(wait_s * 1000 + 500), prv_live_expiry_callback, NULL);
  }
#endif
}

static void prv_save_parked() {
  bool any = false;
  for (int i = 0; i < MAX_PARKED; ++i) {
    any = any || s_parked[i].live_key;
  }
  if (any) {
    persist_write_data(PERSIST_KEY_ALARM_PARKED, s_parked, sizeof(s_parked));
  } else {
    persist_delete(PERSIST_KEY_ALARM_PARKED);
  }
}

static void prv_park_finished(const Alarm *alarm) {
  for (int i = 0; i < MAX_PARKED; ++i) {
    if (s_parked[i].live_key == 0 || s_parked[i].live_key == alarm->live_key) {
      memset(&s_parked[i], 0, sizeof(ParkedAlarm));
      s_parked[i].live_key = alarm->live_key;
      s_parked[i].is_timer = alarm->is_timer;
      s_parked[i].duration_s = alarm->duration_s;
      if (alarm->name) {
        strncpy(s_parked[i].name, alarm->name, ALARM_NAME_SIZE - 1);
      }
      prv_save_parked();
      return;
    }
  }
}

// Brings parked timers that the popup snoozed or restarted back into the list, and forgets those
// the user dismissed or that are gone. Returns whether the list changed.
static bool prv_adopt_parked() {
#if BILLY_LIVE_TIMERS
  bool list_changed = false;
  bool parked_changed = false;
  const time_t now = time(NULL);
  for (int i = 0; i < MAX_PARKED; ++i) {
    ParkedAlarm *parked = &s_parked[i];
    if (parked->live_key == 0) {
      continue;
    }
    const int32_t seconds = live_timer_get_seconds(parked->live_key);
    if (seconds == 0) {
      continue; // Still showing as finished: the user may yet act on the popup.
    }
    if (seconds > 0 && s_manager.pending_alarm_count < MAX_ALARMS) {
      BOBBY_LOG(APP_LOG_LEVEL_INFO, "Live timer %d runs again (%d s left).", parked->live_key, (int)seconds);
      Alarm *alarm = bmalloc(sizeof(Alarm));
      alarm->scheduled_time = now + seconds;
      alarm->wakeup_id = NO_WAKEUP_ID;
      alarm->live_key = parked->live_key;
      alarm->is_timer = parked->is_timer;
      alarm->duration_s = parked->duration_s;
      alarm->name = NULL;
      const size_t name_len = strlen(parked->name);
      if (name_len > 0) {
        alarm->name = bmalloc(name_len + 1);
        memcpy(alarm->name, parked->name, name_len + 1);
      }
      prv_insert_alarm(alarm);
      list_changed = true;
    }
    memset(parked, 0, sizeof(ParkedAlarm));
    parked_changed = true;
  }
  if (parked_changed) {
    prv_save_parked();
  }
  return list_changed;
#else
  return false;
#endif
}

static bool prv_alarm_still_pending(const Alarm *alarm) {
#if BILLY_LIVE_TIMERS
  if (alarm->live_key) {
    // The system drops the timer once it has popped up, or when the user stops it from the timeline.
    return live_timer_get_seconds(alarm->live_key) > 0;
  }
#endif
  return wakeup_query(alarm->wakeup_id, NULL);
}

// Reads the saved alarm times, which are as wide as the time_t of the Billy that wrote them:
// 32 bits before SDK revision 121, 64 bits after.
static void prv_read_times(time_t *times) {
  const int size = persist_get_size(PERSIST_KEY_ALARM_TIMES);
  if (size == (int)(sizeof(int32_t) * MAX_ALARMS)) {
    int32_t narrow[MAX_ALARMS];
    persist_read_data(PERSIST_KEY_ALARM_TIMES, narrow, sizeof(narrow));
    for (int i = 0; i < MAX_ALARMS; ++i) {
      times[i] = narrow[i];
    }
  } else if (size == (int)(sizeof(int64_t) * MAX_ALARMS)) {
    int64_t wide[MAX_ALARMS];
    persist_read_data(PERSIST_KEY_ALARM_TIMES, wide, sizeof(wide));
    for (int i = 0; i < MAX_ALARMS; ++i) {
      times[i] = (time_t)wide[i];
    }
  } else {
    memset(times, 0, sizeof(time_t) * MAX_ALARMS);
  }
}

static void prv_load_alarms() {
  memset(s_parked, 0, sizeof(s_parked));
  if (persist_get_size(PERSIST_KEY_ALARM_PARKED) == (int)sizeof(s_parked)) {
    persist_read_data(PERSIST_KEY_ALARM_PARKED, s_parked, sizeof(s_parked));
  }
  int alarm_count_one = persist_read_int(PERSIST_KEY_ALARM_COUNT_ONE);
  int alarm_count_two = persist_read_int(PERSIST_KEY_ALARM_COUNT_TWO);
  int alarm_count = alarm_count_one < alarm_count_two ? alarm_count_one : alarm_count_two;
  if (alarm_count > MAX_ALARMS) {
    alarm_count = MAX_ALARMS;
  }

  if (alarm_count <= 0) {
    BOBBY_LOG(APP_LOG_LEVEL_INFO, "No alarms known. Deleting all alarms to ensure consistency.");
    wakeup_cancel_all();
    return;
  }

  time_t times[MAX_ALARMS];
  WakeupId wakeup_ids[MAX_ALARMS];
  bool is_timers[MAX_ALARMS];
  char names[MAX_ALARMS][ALARM_NAME_SIZE];
  uint8_t live_keys[MAX_ALARMS];
  uint32_t durations[MAX_ALARMS];
  memset(live_keys, 0, sizeof(live_keys));
  memset(durations, 0, sizeof(durations));

  prv_read_times(times);
  persist_read_data(PERSIST_KEY_ALARM_WAKEUP_IDS, &wakeup_ids, sizeof(wakeup_ids));
  persist_read_data(PERSIST_KEY_ALARM_IS_TIMERS, &is_timers, sizeof(is_timers));
  persist_read_data(PERSIST_KEY_ALARM_NAMES, &names, sizeof(names));
  if (persist_exists(PERSIST_KEY_ALARM_LIVE_KEYS)) {
    persist_read_data(PERSIST_KEY_ALARM_LIVE_KEYS, &live_keys, sizeof(live_keys));
  }
  if (persist_exists(PERSIST_KEY_ALARM_DURATIONS)) {
    persist_read_data(PERSIST_KEY_ALARM_DURATIONS, &durations, sizeof(durations));
  }

  s_manager.pending_alarms = bmalloc(sizeof(Alarm) * alarm_count);
  s_manager.pending_alarm_count = alarm_count;

  bool did_drop_entries = false;

  WakeupId launch_id = 0;
  int32_t launch_cookie = 0;
  bool launched_for_wakeup = wakeup_get_launch_event(&launch_id, &launch_cookie);
  // "Open App" on a live timer's popup launches us with the timer's key.
  const uint32_t launch_live_key =
      (launch_reason() == APP_LAUNCH_TIMELINE_ACTION) ? launch_get_args() : 0;

  int j = 0;
  for (int i = 0; i < alarm_count; ++i) {
    Alarm* alarm = &s_manager.pending_alarms[j];
    alarm->scheduled_time = times[i];
    alarm->wakeup_id = wakeup_ids[i];
    alarm->live_key = live_keys[i];
    alarm->is_timer = is_timers[i];
    alarm->duration_s = is_timers[i] ? durations[i] : 0;
    size_t name_len = 0;
    while (name_len < ALARM_NAME_SIZE - 1 && names[i][name_len] != '\0') {
      ++name_len;
    }
    if (name_len == 0) {
      alarm->name = NULL;
    } else {
      alarm->name = bmalloc(name_len + 1);
      memcpy(alarm->name, names[i], name_len);
      alarm->name[name_len] = '\0';
    }

    const bool is_launch_alarm = alarm->live_key ? (launch_live_key == alarm->live_key)
                                                 : (launched_for_wakeup && launch_id == alarm->wakeup_id);
#if BILLY_LIVE_TIMERS
    if (alarm->live_key && !is_launch_alarm) {
      const int32_t seconds = live_timer_get_seconds(alarm->live_key);
      if (seconds > 0) {
        // The popup may have snoozed or restarted it since we last looked.
        alarm->scheduled_time = time(NULL) + seconds;
      } else if (seconds == 0) {
        // It went off while Billy was closed; its popup may still snooze or restart it.
        prv_park_finished(alarm);
        did_drop_entries = true;
        if (alarm->name) {
          free(alarm->name);
        }
        continue;
      }
    }
#endif
    if (!prv_alarm_still_pending(alarm) && !is_launch_alarm) {
      BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Alarm (key %d, wakeup %d, at %d) no longer exists; dropping.",
                alarm->live_key, (int)alarm->wakeup_id, (int)alarm->scheduled_time);
      did_drop_entries = true;
      if (alarm->name) {
        free(alarm->name);
      }
      continue;
    }
    if (alarm->live_key && is_launch_alarm && alarm->scheduled_time <= time(NULL) + 1) {
      // The system already popped this one up and the user opened Billy from it: hand it to
      // alarm_manager_maybe_alarm() so they can snooze it.
      s_finished_live_alarm = *alarm;
      s_has_finished_live_alarm = true;
      did_drop_entries = true;
      continue;
    }
    ++j;
  }
  s_manager.pending_alarm_count = j;
  if (j == 0) {
    free(s_manager.pending_alarms);
    s_manager.pending_alarms = NULL;
  }

  if (did_drop_entries) {
    BOBBY_LOG(APP_LOG_LEVEL_INFO, "Updating saved data after dropping entries.");
    prv_save_alarms();
  }
}

static void prv_save_alarms() {
  if (s_manager.pending_alarm_count == 0) {
    BOBBY_LOG(APP_LOG_LEVEL_INFO, "No alarms to save. Deleting everything.");
    persist_delete(PERSIST_KEY_ALARM_COUNT_ONE);
    persist_delete(PERSIST_KEY_ALARM_TIMES);
    persist_delete(PERSIST_KEY_ALARM_WAKEUP_IDS);
    persist_delete(PERSIST_KEY_ALARM_IS_TIMERS);
    persist_delete(PERSIST_KEY_ALARM_NAMES);
    persist_delete(PERSIST_KEY_ALARM_LIVE_KEYS);
    persist_delete(PERSIST_KEY_ALARM_DURATIONS);
    persist_delete(PERSIST_KEY_ALARM_COUNT_TWO);
    wakeup_cancel_all();
    prv_schedule_live_expiry();
    return;
  }
  time_t times[MAX_ALARMS];
  WakeupId wakeup_ids[MAX_ALARMS];
  bool is_timers[MAX_ALARMS];
  char names[MAX_ALARMS][ALARM_NAME_SIZE];
  uint8_t live_keys[MAX_ALARMS];
  uint32_t durations[MAX_ALARMS];
  memset(durations, 0, sizeof(durations));
  memset(times, 0, sizeof(times));
  memset(wakeup_ids, 0, sizeof(wakeup_ids));
  memset(is_timers, 0, sizeof(is_timers));
  memset(names, 0, sizeof(names));
  memset(live_keys, 0, sizeof(live_keys));
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    Alarm* alarm = &s_manager.pending_alarms[i];
    times[i] = alarm->scheduled_time;
    wakeup_ids[i] = alarm->wakeup_id;
    is_timers[i] = alarm->is_timer;
    live_keys[i] = alarm->live_key;
    durations[i] = alarm->duration_s;
    if (alarm->name) {
      strncpy(names[i], alarm->name, ALARM_NAME_SIZE);
      names[i][ALARM_NAME_SIZE - 1] = '\0';
    }
  }

  persist_write_int(PERSIST_KEY_ALARM_COUNT_ONE, s_manager.pending_alarm_count);
  persist_write_data(PERSIST_KEY_ALARM_TIMES, &times, sizeof(times));
  persist_write_data(PERSIST_KEY_ALARM_WAKEUP_IDS, &wakeup_ids, sizeof(wakeup_ids));
  persist_write_data(PERSIST_KEY_ALARM_IS_TIMERS, &is_timers, sizeof(is_timers));
  persist_write_data(PERSIST_KEY_ALARM_NAMES, &names, sizeof(names));
  persist_write_data(PERSIST_KEY_ALARM_LIVE_KEYS, &live_keys, sizeof(live_keys));
  persist_write_data(PERSIST_KEY_ALARM_DURATIONS, &durations, sizeof(durations));
  persist_write_int(PERSIST_KEY_ALARM_COUNT_TWO, s_manager.pending_alarm_count);
  BOBBY_LOG(APP_LOG_LEVEL_INFO, "Wrote %d alarms.", s_manager.pending_alarm_count);
  prv_schedule_live_expiry();
}

static void prv_remove_alarm(int to_remove) {
  Alarm* alarm = &s_manager.pending_alarms[to_remove];
  prv_stop_alarm(alarm);

  // We don't want to add an entry for deleting something that is in the present or past.
  // Practically, this prevents us from adding entries when an alarm is dismissed during an active conversation.
  if (conversation_manager_get_current() && alarm->scheduled_time > time(NULL)) {
    ConversationManager *conversation_manager = conversation_manager_get_current();
    ConversationAction action = {
      .type = ConversationActionTypeSetAlarm,
      .action = {
        .set_alarm = {
          .time = alarm->scheduled_time,
          .is_timer = alarm->is_timer,
          .deleted = true,
          .name = NULL,
        }
      }
    };
    if (alarm->name) {
      size_t name_len = strlen(alarm->name);
      action.action.set_alarm.name = bmalloc(name_len + 1);
      strncpy(action.action.set_alarm.name, alarm->name, name_len + 1);
    }
    conversation_manager_add_action(conversation_manager, &action);
  }

  if (alarm->name) {
    free(alarm->name);
  }

  if (s_manager.pending_alarm_count == 1) {
    free(s_manager.pending_alarms);
    s_manager.pending_alarms = NULL;
    s_manager.pending_alarm_count = 0;
    return;
  }
  Alarm* new_alarms = bmalloc(sizeof(Alarm) * (s_manager.pending_alarm_count - 1));
  for (int i = 0, j = 0; i < s_manager.pending_alarm_count; ++i) {
    if (i == to_remove) {
      continue;
    }
    memcpy(&new_alarms[j], &s_manager.pending_alarms[i], sizeof(Alarm));
    ++j;
  }
  s_manager.pending_alarm_count--;
  free(s_manager.pending_alarms);
  s_manager.pending_alarms = new_alarms;
}

bool alarm_manager_maybe_alarm() {
  if (s_has_finished_live_alarm) {
    // Opened from a live timer's popup, which already vibrated: show the snooze screen quietly.
    s_has_finished_live_alarm = false;
    BOBBY_LOG(APP_LOG_LEVEL_INFO, "Opened from live timer %d's popup.", s_finished_live_alarm.live_key);
#if BILLY_LIVE_TIMERS
    // The user is done with the popup: take the finished timer off the timeline and out of
    // Timeline Peek, where it would otherwise linger until the end of its last minute.
    live_timer_cancel(s_finished_live_alarm.live_key);
#endif
    alarm_window_push(s_finished_live_alarm.scheduled_time, s_finished_live_alarm.is_timer,
                      s_finished_live_alarm.name, s_finished_live_alarm.duration_s, false);
    if (s_finished_live_alarm.name) {
      free(s_finished_live_alarm.name);
      s_finished_live_alarm.name = NULL;
    }
    return true;
  }
  if (launch_reason() != APP_LAUNCH_WAKEUP) {
    BOBBY_LOG(APP_LOG_LEVEL_DEBUG, "Not launched by APP_LAUNCH_WAKEUP");
    return false;
  }
  BOBBY_LOG(APP_LOG_LEVEL_INFO, "Launched by APP_LAUNCH_WAKEUP");
  WakeupId id;
  int32_t cookie;
  if (!wakeup_get_launch_event(&id, &cookie)) {
    return false;
  }
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    Alarm* alarm = &s_manager.pending_alarms[i];
    if (!alarm->live_key && alarm->wakeup_id == id) {
      BOBBY_LOG(APP_LOG_LEVEL_INFO, "alarm found! alarming...");
      alarm_window_push(alarm->scheduled_time, alarm->is_timer, alarm->name, alarm->duration_s, true);
      prv_remove_alarm(i);
      prv_save_alarms();
      return true;
    }
  }
  return false;
}

bool alarm_manager_alarm_is_live(time_t when) {
  if (when == 0) {
    return false;
  }
  if (when == s_last_live_time) {
    return true;
  }
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    if (s_manager.pending_alarms[i].scheduled_time == when) {
      return s_manager.pending_alarms[i].live_key != 0;
    }
  }
  return false;
}

time_t alarm_get_time(Alarm* alarm) {
  return alarm->scheduled_time;
}

bool alarm_is_timer(Alarm* alarm) {
  return alarm->is_timer;
}

char* alarm_get_name(Alarm* alarm) {
  return alarm->name;
}

static void prv_handle_set_alarm_request(DictionaryIterator *iterator, void *context) {
  Tuple* tuple = dict_find(iterator, MESSAGE_KEY_SET_ALARM_TIME);
  if (tuple == NULL) {
    return;
  }
  time_t alarm_time = tuple->value->int32;
  tuple = dict_find(iterator, MESSAGE_KEY_SET_ALARM_IS_TIMER);
  if (tuple == NULL) {
    prv_send_alarm_response(E_DOES_NOT_EXIST); // this is mismatched, but E_INVALID_ARGUMENT is taken.
    return;
  }
  bool is_timer = tuple->value->int16;
  if (is_timer) {
    alarm_time += time(NULL);
  }
  tuple = dict_find(iterator, MESSAGE_KEY_SET_ALARM_NAME);
  char* name = NULL;
  if (tuple != NULL && strlen(tuple->value->cstring) > 0) {
    name = tuple->value->cstring;
  }
  StatusCode result = alarm_manager_add_alarm(alarm_time, is_timer, name, true);
  prv_send_alarm_response(result);
  if (result == S_SUCCESS) {
    BOBBY_LOG(APP_LOG_LEVEL_INFO, "Set alarm for %d (is timer: %d)", (int)alarm_time, is_timer);
  } else {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Setting alarm for %d failed: %d", (int)alarm_time, result);
  }
}

static void prv_handle_get_alarm_request(int16_t is_timer, void* context) {
  DictionaryIterator *iter;
  BOBBY_LOG(APP_LOG_LEVEL_INFO, "Retrieving alarms or possibly timers (%d).", is_timer);
  AppMessageResult result = app_message_outbox_begin(&iter);
  if (result != APP_MSG_OK) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Opening dict to respond failed: %d.", result);
    return;
  }
  int write_index = 0;
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    Alarm* alarm = &s_manager.pending_alarms[i];
    if (alarm->is_timer == is_timer) {
      ++write_index;
      dict_write_int32(iter, MESSAGE_KEY_GET_ALARM_RESULT + write_index, (int32_t)alarm->scheduled_time);
      dict_write_cstring(iter, MESSAGE_KEY_GET_ALARM_NAME + write_index, alarm->name);
    }
  }
  dict_write_int16(iter, MESSAGE_KEY_GET_ALARM_RESULT, write_index);
  dict_write_int32(iter, MESSAGE_KEY_CURRENT_TIME, (int32_t)time(NULL));
  result = app_message_outbox_send();
  if (result != APP_MSG_OK) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Sending alarm list to phone failed: %d.", result);
    return;
  }
  BOBBY_LOG(APP_LOG_LEVEL_INFO, "Sent alarm list.");
}

static void prv_handle_cancel_alarm_request(DictionaryIterator* iterator, void* context) {
  Tuple* tuple = dict_find(iterator, MESSAGE_KEY_CANCEL_ALARM_TIME);
  time_t target_time = tuple->value->int32;
  tuple = dict_find(iterator, MESSAGE_KEY_CANCEL_ALARM_IS_TIMER);
  int16_t is_timer = 0;
  if (tuple != NULL) {
    is_timer = tuple->value->int16;
  }
  if (target_time != 0) {
    int result = alarm_manager_cancel_alarm(target_time, is_timer);
    prv_send_alarm_response(result);
    return;
  }
  // if we don't have a target time we'll just delete the first one of whatever we find.
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    Alarm* alarm = &s_manager.pending_alarms[i];
    if (alarm->is_timer == is_timer) {
      prv_remove_alarm(i);
      prv_save_alarms();
      prv_promote_to_live();
      // TODO: we should probably tell it which alarm we removed...
      prv_send_alarm_response(S_SUCCESS);
      return;
    }
  }
  // we've got nothing. return a failure.
  prv_send_alarm_response(E_INVALID_ARGUMENT);
}

static void prv_handle_app_message_inbox_received(DictionaryIterator *iterator, void *context) {
  Tuple* tuple = dict_find(iterator, MESSAGE_KEY_SET_ALARM_TIME);
  if (tuple != NULL) {
    prv_handle_set_alarm_request(iterator, context);
    return;
  }
  tuple = dict_find(iterator, MESSAGE_KEY_GET_ALARM_OR_TIMER);
  if (tuple != NULL) {
    prv_handle_get_alarm_request(tuple->value->int16, context);
  }
  tuple = dict_find(iterator, MESSAGE_KEY_CANCEL_ALARM_TIME);
  if (tuple != NULL) {
    prv_handle_cancel_alarm_request(iterator, context);
  }
}

static void prv_send_alarm_response(StatusCode response) {
  DictionaryIterator *iter;
  AppMessageResult result = app_message_outbox_begin(&iter);
  if (result != APP_MSG_OK) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Returning status code %d to phone failed in open: %d.", response, result);
    return;
  }
  dict_write_int32(iter, MESSAGE_KEY_SET_ALARM_RESULT, response);
  result = app_message_outbox_send();
  if (result != APP_MSG_OK) {
    BOBBY_LOG(APP_LOG_LEVEL_WARNING, "Returning status code %d to phone failed in send: %d.", response, result);
    return;
  }
  BOBBY_LOG(APP_LOG_LEVEL_INFO, "Sent alarm response %d", response);
}

static void prv_wakeup_handler(WakeupId wakeup_id, int32_t cookie) {
  BOBBY_LOG(APP_LOG_LEVEL_INFO, "it's the wakeup handler! (%d, %d)", wakeup_id, cookie);
  for (int i = 0; i < s_manager.pending_alarm_count; ++i) {
    Alarm* alarm = &s_manager.pending_alarms[i];
    BOBBY_LOG(APP_LOG_LEVEL_INFO, "comparing %d == %d", alarm->wakeup_id, wakeup_id);
    if (alarm->wakeup_id == wakeup_id) {
      BOBBY_LOG(APP_LOG_LEVEL_INFO, "alarm found! alarming...");
      alarm_window_push(alarm->scheduled_time, alarm->is_timer, alarm->name, alarm->duration_s, true);
      prv_remove_alarm(i);
      prv_save_alarms();
      break;
    }
  }
}
