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


#include "formatted_text_layer.h"
#include "fonts.h"
#include "style.h"
#include "memory/malloc.h"

#include <pebble.h>

#include "memory/sdk.h"

typedef enum {
  FragmentTypeTitle,
  FragmentTypeSubtitle,
  FragmentTypeBody,
} FragmentType;

typedef struct {
  FragmentType type;
  const char *text;
  size_t text_length;
  int16_t vertical_offset;
} TextFragment;

typedef struct {
  const char* text;
  GFont title_font;
  GFont subtitle_font;
  GFont body_font;
  TextFragment* fragments;
  size_t fragment_count;
  size_t largest_fragment_length;
  GTextAlignment alignment;
  int16_t total_height;
  // Round screens: lines follow the screen's curve and never straddle a page of the scroll layer.
  bool flow;
  uint8_t flow_inset;
  GPoint flow_origin; // Where the layer's top left is on screen before any scrolling.
  GRect flow_page;    // The scroll layer's frame on screen, which pages are measured in.
} FormattedTextLayerData;

// Text attributes for a fragment that starts at vertical_offset in the layer, or NULL without flow.
static GTextAttributes *prv_fragment_attributes(FormattedTextLayerData *data, int16_t vertical_offset) {
  if (!data->flow) {
    return NULL;
  }
  GTextAttributes *attributes = graphics_text_attributes_create();
  if (!attributes) {
    return NULL;
  }
  graphics_text_attributes_enable_screen_text_flow(attributes, data->flow_inset);
  graphics_text_attributes_enable_paging(attributes,
                                         GPoint(data->flow_origin.x, data->flow_origin.y + vertical_offset),
                                         data->flow_page);
  return attributes;
}

static void prv_layer_update(Layer *layer, GContext *ctx);
static int prv_segment_upper_bound(const char* text);
static void prv_recalculate(FormattedTextLayer* layer);
static void prv_fragment(FormattedTextLayerData* data);
static void prv_layout(FormattedTextLayer* layer);

FormattedTextLayer* formatted_text_layer_create(GRect frame) {
  Layer *layer = blayer_create_with_data(frame, sizeof(FormattedTextLayerData));
  FormattedTextLayerData *data = layer_get_data(layer);
  const FontsConfig *fonts = fonts_get_config();
  memset(data, 0, sizeof(FormattedTextLayerData));
  data->title_font = fonts->title_font;
  data->subtitle_font = fonts-> small_font;
  data->body_font = fonts->text_font;
  data->alignment = GTextAlignmentLeft;
  layer_set_update_proc(layer, prv_layer_update);
  return layer;
}

Layer* formatted_text_layer_get_layer(FormattedTextLayer* layer) {
  return layer;
}

void formatted_text_layer_destroy(FormattedTextLayer* layer) {
  FormattedTextLayerData *data = layer_get_data(layer);
  free(data->fragments);
  layer_destroy(layer);
}

void formatted_text_layer_set_text(FormattedTextLayer* layer, const char* text) {
  FormattedTextLayerData *data = layer_get_data(layer);
  data->text = text;
  prv_recalculate(layer);
}

void formatted_text_layer_set_title_font(FormattedTextLayer* layer, GFont font) {
  FormattedTextLayerData *data = layer_get_data(layer);
  data->title_font = font;
  prv_recalculate(layer);
}

void formatted_text_layer_set_subtitle_font(FormattedTextLayer* layer, GFont font) {
  FormattedTextLayerData *data = layer_get_data(layer);
  data->subtitle_font = font;
  prv_recalculate(layer);
}

void formatted_text_layer_set_body_font(FormattedTextLayer* layer, GFont font) {
  FormattedTextLayerData *data = layer_get_data(layer);
  data->body_font = font;
  prv_recalculate(layer);
}

void formatted_text_layer_set_text_alignment(FormattedTextLayer* layer, GTextAlignment alignment) {
  FormattedTextLayerData *data = layer_get_data(layer);
  data->alignment = alignment;
  prv_recalculate(layer);
}

static void prv_layer_update(Layer *layer, GContext *ctx) {
  FormattedTextLayerData *data = layer_get_data(layer);
  GRect bounds = layer_get_bounds(layer);
  GFont font_lookup[3] = {
    data->title_font,
    data->subtitle_font,
    data->body_font,
  };
  graphics_context_set_text_color(ctx, GColorBlack);
  char *buffer = bmalloc(data->largest_fragment_length + 1);
  for (size_t i = 0; i < data->fragment_count; ++i) {
    TextFragment *fragment = &data->fragments[i];
    if (fragment->text_length == 0) {
      continue;
    }
    // If we're off the bottom of the screen, stop - there's no more work to do.
    if (layer_convert_point_to_screen(layer, GPoint(0, fragment->vertical_offset)).y > PBL_DISPLAY_HEIGHT) {
      break;
    }
    // If the next fragment starts before the beginning of the screen, skip ahead.
    if (i < data->fragment_count - 1) {
      TextFragment *next_fragment = &data->fragments[i+1];
      if (layer_convert_point_to_screen(layer, GPoint(0, next_fragment->vertical_offset)).y < -10) {
        continue;
      }
    }
    // We're at least partially on screen, get to it
    GRect frame = GRect(0, fragment->vertical_offset, bounds.size.w, 10000);
    strncpy(buffer, fragment->text, fragment->text_length);
    buffer[fragment->text_length] = '\0';
    GTextAttributes *attributes = prv_fragment_attributes(data, fragment->vertical_offset);
    graphics_draw_text(ctx, buffer, font_lookup[fragment->type], frame, GTextOverflowModeWordWrap, data->alignment, attributes);
    if (attributes) {
      graphics_text_attributes_destroy(attributes);
    }
  }
  free(buffer);
}

static void prv_fragment(FormattedTextLayerData *data) {
  if (data->fragments) {
    free(data->fragments);
  }
  int max_fragment_count = prv_segment_upper_bound(data->text);
  data->largest_fragment_length = 0;
  data->fragments = bmalloc(max_fragment_count * sizeof(TextFragment));
  size_t text_length = strlen(data->text);
  const char* ptr = data->text;
  TextFragment* last_fragment = &data->fragments[data->fragment_count++];
  last_fragment->text = ptr;
  last_fragment->type = FragmentTypeBody;
  while ((ptr = strchr(ptr, '#')) != NULL) {
    last_fragment->text_length = ptr - last_fragment->text;
    if (last_fragment->text_length > data->largest_fragment_length) {
      data->largest_fragment_length = last_fragment->text_length;
    }

    TextFragment *fragment = &data->fragments[data->fragment_count++];
    fragment->text = ptr;
    fragment->text_length = 0;
    int hash_count = 0;
    bool hashing = true;
    while (fragment->text[fragment->text_length] != '\n') {
      if (hashing && fragment->text[fragment->text_length] == '#') {
        ++hash_count;
        ++fragment->text;
      } else if (hashing && fragment->text[fragment->text_length] == ' ') {
        ++fragment->text;
      } else {
        hashing = false;
        ++fragment->text_length;
      }
    }
    switch (hash_count) {
      case 1:
        fragment->type = FragmentTypeTitle;
        break;
      case 2:
      default:
        fragment->type = FragmentTypeSubtitle;
        break;
    }
    ptr = fragment->text + fragment->text_length;
    if (*ptr == '\n') {
      ++ptr;
    }
    last_fragment = &data->fragments[data->fragment_count++];
    last_fragment->text = ptr;
    last_fragment->type = FragmentTypeBody;
  }
  if (last_fragment) {
    last_fragment->text_length = text_length - (last_fragment->text - data->text);
    if (last_fragment->text_length > data->largest_fragment_length) {
      data->largest_fragment_length = last_fragment->text_length;
    }
  }
}

static void prv_layout(FormattedTextLayer* layer) {
  FormattedTextLayerData *data = layer_get_data(layer);
  GRect bounds = layer_get_bounds(layer);
  GRect sizing_frame = GRect(0, 0, bounds.size.w, 10000);

  char *buffer = bmalloc(data->largest_fragment_length + 1);

  GFont font_lookup[3] = {
    data->title_font,
    data->subtitle_font,
    data->body_font,
  };

  int16_t y = 0;

  for (size_t i = 0; i < data->fragment_count; ++i) {
    // We need to copy the text out of the fragment, because it's not null-terminated, and Pebble doesn't take lengths.
    TextFragment *fragment = &data->fragments[i];
    if (fragment->text_length == 0) {
      continue;
    }
    strncpy(buffer, fragment->text, fragment->text_length);
    buffer[fragment->text_length] = '\0';
    GTextAttributes *attributes = prv_fragment_attributes(data, y);
    GSize size = graphics_text_layout_get_content_size_with_attributes(
        buffer, font_lookup[fragment->type], sizing_frame, GTextOverflowModeWordWrap, data->alignment, attributes);
    if (attributes) {
      graphics_text_attributes_destroy(attributes);
    }
    fragment->vertical_offset = y;
    y += size.h;
  }
  data->total_height = y;
  free(buffer);
}

static void prv_recalculate(FormattedTextLayer* layer) {
  FormattedTextLayerData *data = layer_get_data(layer);
  if (!data->text) {
    return;
  }
  prv_fragment(data);
  prv_layout(layer);
  layer_mark_dirty(layer);
}

static int prv_segment_upper_bound(const char* text) {
  int count = 1;
  const char* ptr = text;
  while ((ptr = strchr(ptr, '#')) != NULL) {
    count += 2;
    // '##' starts a new segment, so we don't want to start a segment for each '#' when that appears.
    if (*++ptr == '#') {
      ++ptr;
    }
  }
  return count;
}

GSize formatted_text_layer_get_content_size(FormattedTextLayer* layer) {
  GRect bounds = layer_get_bounds(layer);
  FormattedTextLayerData *data = layer_get_data(layer);
  return GSize(bounds.size.w, data->total_height);
}

void formatted_text_layer_flow_in_scroll_layer(FormattedTextLayer* layer, ScrollLayer *scroll_layer) {
#if defined(PBL_ROUND)
  FormattedTextLayerData *data = layer_get_data(layer);
  // The scroll layer sits directly in the window, whose origin is the screen's.
  const GRect page = layer_get_frame(scroll_layer_get_layer(scroll_layer));
  const GRect frame = layer_get_frame(layer);
  data->flow = true;
  // Round screens read best centred.
  data->alignment = GTextAlignmentCenter;
  data->flow_inset = ROUND_FLOW_INSET;
  data->flow_page = page;
  data->flow_origin = GPoint(page.origin.x + frame.origin.x, page.origin.y + frame.origin.y);
  scroll_layer_set_paging(scroll_layer, true);
  prv_recalculate(layer);
#endif
}
