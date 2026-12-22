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

#ifndef COLOURS_H
#define COLOURS_H

#include <pebble.h>

#define ACCENT_COLOUR GColorCeleste
#define BRANDED_BACKGROUND_COLOUR COLOR_FALLBACK(ACCENT_COLOUR, GColorWhite)
#define SELECTION_HIGHLIGHT_COLOUR COLOR_FALLBACK(ACCENT_COLOUR, GColorBlack)

void bobby_status_bar_config(StatusBarLayer *status_bar);
void bobby_status_bar_result_pane_config(StatusBarLayer *status_bar);

// Room kept clear of the left and right edges of a round screen, for long text.
#if defined(PBL_ROUND)
#define ROUND_TEXT_INSET 26
#else
#define ROUND_TEXT_INSET 0
#endif

// Gap between flowing text and the edge of a round screen.
#define ROUND_FLOW_INSET 8

// Frame of scrolling text: full width on round screens, where the text follows the screen's edge
// (see formatted_text_layer_flow_in_scroll_layer), and inset by margin elsewhere.
#if defined(PBL_ROUND)
#define SCROLL_TEXT_FRAME(margin, y, width, height) GRect(0, (y), (width), (height))
#else
#define SCROLL_TEXT_FRAME(margin, y, width, height) GRect((margin), (y), (width) - 2 * (margin), (height))
#endif

#endif //COLOURS_H
