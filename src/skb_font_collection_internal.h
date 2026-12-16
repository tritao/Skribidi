// SPDX-FileCopyrightText: 2025 Mikko Mononen
// SPDX-License-Identifier: MIT

#ifndef SKB_FONT_COLLECTION_INTERNAL_H
#define SKB_FONT_COLLECTION_INTERNAL_H

#include <stdint.h>

#include "skribidi/skb_font_collection.h"

// harfbuzz forward declarations
typedef struct hb_font_t hb_font_t;
typedef struct hb_set_t hb_set_t;

#define SKB_FONT_MATCH_CACHE_SIZE 32
#define SKB_FONT_MATCH_CACHE_MAX_RESULTS 16

typedef struct skb__font_match_cache_entry_t {
	uint64_t generation;
	uint8_t script;
	uint8_t font_family;
	skb_weight_t weight;
	skb_style_t style;
	skb_stretch_t stretch;
	int32_t requested_cap;
	int32_t results_count;
	skb_font_handle_t results[SKB_FONT_MATCH_CACHE_MAX_RESULTS];
} skb__font_match_cache_entry_t;

typedef struct skb_font_collection_t {
	uint32_t id;				// ID of the font collection.
	uint64_t generation;			// Changes when fonts are added or removed.

	skb_font_t* fonts;			// Array of fonts in the collection.
	int32_t fonts_count;		// Number of fonts in the collection.
	int32_t fonts_cap;			// Capacity of the fonts array.

	int32_t fonts_free_list;

	skb_font_fallback_func_t* fallback_func;	// Function to call when no fonts are found.
	void* fallback_context;						// Context passed to the fallback function.
	skb_font_codepoint_fallback_func_t* codepoint_fallback_func;
	void* codepoint_fallback_context;

	skb__font_match_cache_entry_t match_cache[SKB_FONT_MATCH_CACHE_SIZE];

} skb_font_collection_t;

typedef struct skb_font_t {
	int32_t next_free;
	uint32_t generation;		// Generation index used to identify stale handles.
	skb_font_handle_t handle;	// Unique identifier of the font.
	uint64_t hash;				// Hash of the name, used as unique identifier.
	char* name;					// Name of the font (file name)

	hb_font_t* hb_font;			// Associate harfbuzz font.
	hb_set_t* unicodes;			// Set of codepoints supported by the font.

	int32_t upem;				// units per em square.
	float upem_scale;			// 1 / upem.

	skb_font_metrics_t metrics;			// Font metrics (ascender, etc).
	skb_caret_metrics_t caret_metrics;	// Caret metrics (offset, slope)

	uint8_t* scripts;			// Supported scripts
	int32_t scripts_count;		// Number of supported scripts

	uint8_t font_family;		// font family identifier.
	uint8_t style;				// Normal, italic, oblique (skb_font_style_t)
	float stretch;				// From 0.5 (ultra condensed) -> 1.0 (normal) -> 2.0 (ultra wide).
	int32_t weight;				// weight of the font (400 = regular).

	skb_baseline_set_t* baseline_sets;	// Baseline sets (one for each requested script/direction combo).
	int32_t baseline_sets_count;		// Number of baseline sets
	int32_t baseline_sets_cap;			// Capacity of the baseline sets

	skb_rect2_t* glyph_bounds;	// Array of glyph bounds.
	int32_t glyph_bounds_count;
} skb_font_t;

#endif // SKB_FONT_COLLECTION_INTERNAL_H
