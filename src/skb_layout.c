// SPDX-FileCopyrightText: 2025 Mikko Mononen
// SPDX-License-Identifier: MIT

#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <float.h>
#include <stdlib.h>
#include <string.h>

#include "hb.h"
#include "SheenBidi/SheenBidi.h"
#include "graphemebreak.h"
#include "linebreak.h"
#include "wordbreak.h"
#ifndef SKB_DISABLE_BUDOUX
#include "budoux.h"
#endif

#include "skribidi/skb_common.h"
#include "skribidi/skb_layout.h"
#include "skribidi/skb_icon_collection.h"

#include "skb_common_internal.h"
#include "skb_layout_internal.h"
#include "skb_font_collection_internal.h"


#define SB_SCRIPT_COMMON SBScriptZYYY
#define SB_SCRIPT_INHERITED SBScriptZINH

#if defined(__EMSCRIPTEN__)
#define SKB_THREAD_LOCAL
#elif defined(_MSC_VER)
#define SKB_THREAD_LOCAL __declspec(thread)
#else
#define SKB_THREAD_LOCAL _Thread_local
#endif

static bool skb__is_pure_ascii_with_lf(const uint32_t* text, int32_t text_count)
{
	for (int32_t i = 0; i < text_count; i++) {
		const uint32_t c = text[i];
		if ((c < 0x20u || c > 0x7Eu) && c != '\n')
			return false;
	}
	return true;
}

// Struct used to pass temporary state during layout.
typedef struct skb__layout_build_context_t {
	uint8_t* emoji_types_buffer;
	skb_temp_alloc_t* temp_alloc;
	const skb_layout_t* reusable_culling_layout;
	int32_t culling_edit_start;
	int32_t culling_edit_end;
	bool incremental_rows;
	int32_t edit_delta;
} skb__layout_build_context_t;


static void skb__materialize_shape_for_reflow(skb_layout_t* layout, bool positions);
static bool skb__verify_ascii_shape(const skb_layout_t* layout);
static bool skb__verify_ascii_no_line_breaks(const skb_layout_t* layout);
static bool skb__verify_indexed_ascii_rows(const skb_layout_t* layout);

static void skb__release_row_block(skb__row_block_t* block)
{
	if (!block || --block->references > 0) return;
	skb_free(block->lines);
	skb_free(block->runs);
	skb_free(block);
}

static void skb__release_row_pieces(skb_layout_t* layout)
{
	for (int32_t i = 0; i < layout->row_pieces_count; ++i)
		skb__release_row_block(layout->row_pieces[i].block);
	skb_free(layout->row_pieces);
	layout->row_pieces = NULL;
	layout->row_pieces_count = layout->row_pieces_cap = 0;
	if (layout->row_cache) {
		skb_free(layout->row_cache->lines);
		skb_free(layout->row_cache->runs);
		skb_free(layout->row_cache);
		layout->row_cache = NULL;
	}
}

static void skb__detach_rows(skb_layout_t* layout, bool reuse)
{
	if (layout->row_block) {
		skb__row_block_t* block = layout->row_block;
		if (reuse && block->references == 1) {
			block->lines = NULL;
			block->runs = NULL;
		} else {
			layout->lines = NULL;
			layout->layout_runs = NULL;
			layout->lines_cap = layout->layout_runs_cap = 0;
		}
		skb__release_row_block(block);
		layout->row_block = NULL;
	}
	skb__release_row_pieces(layout);
}

static void skb__retain_flat_rows(skb_layout_t* layout)
{
	if (!layout->ascii_rows_valid || layout->row_block || layout->row_pieces_count) return;
	assert(layout->lines_count == layout->layout_runs_count);
	layout->row_block = skb_malloc(sizeof(*layout->row_block));
	*layout->row_block = (skb__row_block_t){
		.references = 1, .count = layout->lines_count,
		.lines = layout->lines, .runs = layout->layout_runs,
	};
}

static void skb__append_row_piece(skb_layout_t* layout, skb__row_block_t* block,
	int32_t source, int32_t destination, int32_t count, int32_t text_delta)
{
	if (!count) return;
	assert(source >= 0 && source + count <= block->count);
	if (layout->row_pieces_count) {
		skb__row_piece_t* last = &layout->row_pieces[layout->row_pieces_count - 1];
		if (last->block == block && last->text_delta == text_delta &&
			last->source_start + last->count == source &&
			last->destination_start + last->count == destination) {
			last->count += count;
			return;
		}
	}
	SKB_ARRAY_RESERVE(layout->row_pieces, layout->row_pieces_count + 1);
	layout->row_pieces[layout->row_pieces_count++] = (skb__row_piece_t){
		.block = block, .source_start = source, .destination_start = destination,
		.count = count, .text_delta = text_delta,
	};
	block->references++;
	if (!layout->row_cache) {
		layout->row_cache = skb_malloc(sizeof(*layout->row_cache));
		SKB_ZERO_STRUCT(layout->row_cache);
	}
}

static void skb__append_row_range(skb_layout_t* next, const skb_layout_t* old,
	int32_t start, int32_t end)
{
	if (start == end) return;
	if (!old->row_pieces_count) {
		assert(old->row_block);
		skb__append_row_piece(next, old->row_block, start, start, end - start, 0);
		return;
	}
	for (int32_t i = 0; i < old->row_pieces_count; ++i) {
		const skb__row_piece_t* piece = &old->row_pieces[i];
		const int32_t lo = skb_maxi(start, piece->destination_start);
		const int32_t hi = skb_mini(end, piece->destination_start + piece->count);
		if (lo < hi)
			skb__append_row_piece(next, piece->block,
				piece->source_start + lo - piece->destination_start, lo, hi - lo, piece->text_delta);
	}
}

static const skb__row_piece_t* skb__row_piece_at(const skb_layout_t* layout, int32_t index)
{
	int32_t lo = 0, hi = layout->row_pieces_count;
	while (lo < hi) {
		const int32_t mid = lo + (hi - lo) / 2;
		const skb__row_piece_t* piece = &layout->row_pieces[mid];
		if (index >= piece->destination_start + piece->count) lo = mid + 1;
		else hi = mid;
	}
	assert(lo < layout->row_pieces_count);
	return &layout->row_pieces[lo];
}

static void skb__copy_rows(skb_layout_t* next, const skb_layout_t* old)
{
	SKB_ARRAY_RESERVE(next->lines, old->lines_count);
	SKB_ARRAY_RESERVE(next->layout_runs, old->layout_runs_count);
	for (int32_t i = 0; i < old->lines_count; ++i)
		next->lines[i] = skb_layout_get_line_at(old, i);
	for (int32_t i = 0; i < old->layout_runs_count; ++i)
		next->layout_runs[i] = skb_layout_get_layout_run_at(old, i);
}

static void skb__materialize_rows(skb_layout_t* layout)
{
	if (!layout->row_pieces_count && (!layout->row_block || layout->row_block->references == 1)) {
		skb__detach_rows(layout, true);
		return;
	}
	skb_layout_line_t* lines = skb_malloc((size_t)layout->lines_count * sizeof(*lines));
	skb_layout_run_t* runs = skb_malloc((size_t)layout->layout_runs_count * sizeof(*runs));
	for (int32_t i = 0; i < layout->lines_count; ++i) lines[i] = skb_layout_get_line_at(layout, i);
	for (int32_t i = 0; i < layout->layout_runs_count; ++i) runs[i] = skb_layout_get_layout_run_at(layout, i);
	skb__detach_rows(layout, false);
	layout->lines = lines;
	layout->layout_runs = runs;
	layout->lines_cap = layout->lines_count;
	layout->layout_runs_cap = layout->layout_runs_count;
}

static void skb__release_shape_block(skb__shape_block_t* block)
{
	if (!block || --block->references > 0) return;
	skb_free(block->text);
	skb_free(block->properties);
	skb_free(block->glyphs);
	skb_free(block->clusters);
	skb_free(block);
}

static void skb__retain_flat_shape(skb_layout_t* layout)
{
	assert(!layout->shape_block && !layout->shape_pieces_count);
	skb__shape_block_t* block = skb_malloc(sizeof(*block));
	*block = (skb__shape_block_t){
		.references = 1, .text = layout->text, .properties = layout->text_props,
		.glyphs = layout->glyphs, .clusters = layout->clusters,
	};
	layout->shape_block = block;
	layout->ascii_shape_valid = skb__verify_ascii_shape(layout);
	layout->ascii_rows_valid = layout->ascii_shape_valid && skb__verify_indexed_ascii_rows(layout);
	layout->ascii_no_line_breaks = layout->ascii_shape_valid && skb__verify_ascii_no_line_breaks(layout);
	skb__retain_flat_rows(layout);
}

static void skb__release_shape_pieces(skb_layout_t* layout)
{
	for (int32_t i = 0; i < layout->shape_pieces_count; ++i)
		skb__release_shape_block(layout->shape_pieces[i].block);
	skb_free(layout->shape_pieces);
	layout->shape_pieces = NULL;
	layout->shape_pieces_count = layout->shape_pieces_cap = 0;
	if (layout->shape_cache) {
		skb_free(layout->shape_cache->text);
		skb_free(layout->shape_cache->properties);
		skb_free(layout->shape_cache->glyphs);
		skb_free(layout->shape_cache->clusters);
		skb_free(layout->shape_cache);
		layout->shape_cache = NULL;
	}
}

static void skb__detach_shape(skb_layout_t* layout, bool reuse)
{
	if (layout->shape_block) {
		skb__shape_block_t* block = layout->shape_block;
		if (reuse && block->references == 1) {
			// Transfer unique buffers back to the mutable builder.
			block->text = NULL;
			block->properties = NULL;
			block->glyphs = NULL;
			block->clusters = NULL;
		} else {
			layout->text = NULL;
			layout->text_props = NULL;
			layout->glyphs = NULL;
			layout->clusters = NULL;
			layout->text_cap = layout->glyphs_cap = layout->clusters_cap = 0;
		}
		skb__release_shape_block(block);
		layout->shape_block = NULL;
	}
	skb__release_shape_pieces(layout);
	if (!reuse) {
		skb_free(layout->text);
		skb_free(layout->text_props);
		skb_free(layout->glyphs);
		skb_free(layout->clusters);
	}
}

static void skb__append_shape_piece(skb_layout_t* layout, skb__shape_block_t* block,
	int32_t source_start, int32_t count, int32_t* destination)
{
	if (!count) return;
	if (layout->shape_pieces_count > 0) {
		skb__shape_piece_t* previous = &layout->shape_pieces[layout->shape_pieces_count - 1];
		if (previous->block == block && previous->source_start + previous->count == source_start) {
			previous->count += count;
			*destination += count;
			return;
		}
	}
	SKB_ARRAY_RESERVE(layout->shape_pieces, layout->shape_pieces_count + 1);
	layout->shape_pieces[layout->shape_pieces_count++] = (skb__shape_piece_t){
		.block = block, .source_start = source_start,
		.destination_start = *destination, .count = count,
	};
	block->references++;
	*destination += count;
}

static void skb__append_shape_range(skb_layout_t* next, const skb_layout_t* source,
	int32_t start, int32_t end, int32_t* destination)
{
	if (start == end) return;
	if (!source->shape_pieces_count) {
		assert(source->shape_block);
		skb__append_shape_piece(next, source->shape_block, start, end - start, destination);
		return;
	}
	for (int32_t i = 0; i < source->shape_pieces_count; ++i) {
		const skb__shape_piece_t* piece = &source->shape_pieces[i];
		const int32_t lo = skb_maxi(start, piece->destination_start);
		const int32_t hi = skb_mini(end, piece->destination_start + piece->count);
		if (lo < hi)
			skb__append_shape_piece(next, piece->block,
				piece->source_start + lo - piece->destination_start, hi - lo, destination);
	}
}

//
// Content
//

skb_content_run_t skb_content_run_make_utf8(const char* text, int32_t text_count, skb_attribute_set_t attributes, intptr_t content_id)
{
	return (skb_content_run_t) {
		.type = SKB_CONTENT_RUN_UTF8,
		.content_id = content_id,
		.utf8 = {
			.text = text,
			.text_count = text_count,
		},
		.attributes = attributes,
	};
}


skb_content_run_t skb_content_run_make_utf32(const uint32_t* text, int32_t text_count, skb_attribute_set_t attributes, intptr_t content_id)
{
	return (skb_content_run_t) {
		.type = SKB_CONTENT_RUN_UTF32,
		.content_id = content_id,
		.utf32 = {
			.text = text,
			.text_count = text_count,
		},
		.attributes = attributes,
	};
}


skb_content_run_t skb_content_run_make_object(intptr_t data, float width, float height, skb_attribute_set_t attributes, intptr_t content_id)
{
	return (skb_content_run_t) {
		.type = SKB_CONTENT_RUN_OBJECT,
		.content_id = content_id,
		.object = {
			.data = data,
			.width = width,
			.height = height,
		},
		.attributes = attributes,
	};
}

skb_content_run_t skb_content_run_make_icon(skb_icon_handle_t icon_handle, float width, float height, skb_attribute_set_t attributes, intptr_t content_id)
{
	return (skb_content_run_t) {
		.type = SKB_CONTENT_RUN_ICON,
		.content_id = content_id,
		.icon = {
			.icon_handle = icon_handle,
			.width = width,
			.height = height,
		},
		.attributes = attributes,
	};
}

//
// Utils
//

uint64_t skb_layout_params_hash_append(uint64_t hash, const skb_layout_params_t* params)
{
	hash = skb_hash64_append_uint32(hash, params->font_collection ? skb_font_collection_get_id(params->font_collection) : 0);
	hash = skb_hash64_append_uint64(hash, params->font_collection ? skb_font_collection_get_generation(params->font_collection) : 0);
	hash = skb_hash64_append_uint32(hash, params->icon_collection ? skb_icon_collection_get_id(params->icon_collection) : 0);
	hash = skb_hash64_append_uint32(hash, params->attribute_collection ? skb_attribute_collection_get_id(params->attribute_collection) : 0);
	hash = skb_hash64_append_float(hash, params->layout_width);
	hash = skb_hash64_append_float(hash, params->layout_height);
	hash = skb_hash64_append_uint8(hash, params->flags);
	hash = skb_attributes_hash_append(hash, params->layout_attributes);

	return hash;
}

static hb_script_t skb__sb_script_to_hb(SBScript script)
{
	const SBUInt32 script_tag = SBScriptGetUnicodeTag(script);
	return hb_script_from_iso15924_tag(script_tag);
}

uint32_t skb_script_to_iso15924_tag(uint8_t script)
{
	return SBScriptGetUnicodeTag(script);
}

typedef struct skb__script_tag_t {
	uint32_t tag;
	uint8_t script;
} skb__script_tag_t;

enum {
	SKB_MAX_SCRIPTS = 0xab+1, // This is highest SBScript value + 1
};

static int32_t skb__compare_script_tags(const void* a, const void* b)
{
	const skb__script_tag_t* sa = a;
	const skb__script_tag_t* sb = b;
	return (int32_t)sa->tag - (int32_t)sb->tag;
}

uint8_t skb_script_from_iso15924_tag(uint32_t script_tag)
{
	// Sheenbidi does not provide script reverse lookup, make one.
	// Create SBScript -> ISO-15924 table, which can be binary searched.
	static skb__script_tag_t script_tags[SKB_MAX_SCRIPTS] = {0};
	static bool initialized = false;
	if (!initialized) {
		for (int32_t sb_script = 0; sb_script < SKB_MAX_SCRIPTS; sb_script++) {
			// SBScript -> ISO-15924
			script_tags[sb_script].tag = SBScriptGetUnicodeTag((uint8_t)sb_script);
			script_tags[sb_script].script = (uint8_t)sb_script;
		}
		// Sort in tag order
		qsort(script_tags, SKB_MAX_SCRIPTS, sizeof(skb__script_tag_t), skb__compare_script_tags);
		initialized = true;
	}

	// Binary search tag.
	int32_t low = 0;
	int32_t high = SKB_MAX_SCRIPTS - 1;
	while (low != high) {
		const int32_t mid = low + (high - low + 1) / 2; // ceil
		if (script_tags[mid].tag > script_tag)
			high = mid - 1;
		else
			low = mid;
	}
	if (script_tags[low].tag == script_tag)
		return script_tags[low].script;

	return SBScriptNil;
}

static bool skb__is_japanese_script(uint8_t script)
{
	return script == SBScriptHANI || script == SBScriptHIRA || script == SBScriptKANA;
}

static skb_attribute_set_t skb__get_run_attributes(const skb_layout_t* layout, skb_range_t attributes_range)
{
	return (skb_attribute_set_t) {
		.attributes = layout->attributes + attributes_range.start,
		.attributes_count = attributes_range.end - attributes_range.start,
		// Attributes inherit layout's base attributes.
		.parent_set = (layout->params.layout_attributes.attributes_count > 0) ? &layout->params.layout_attributes : NULL,
	};
}

//
// Itemization
//

typedef struct skb__script_run_iter_t {
	const skb_text_property_t* text_props;
	int32_t pos;
	int32_t end;
} skb__script_run_iter_t;

static skb__script_run_iter_t skb__script_run_iter_make(skb_range_t range, const skb_text_property_t* text_attribs)
{
	skb__script_run_iter_t iter = {
		.text_props = text_attribs,
		.pos = range.start,
		.end = range.end,
	};
	return iter;
}

static bool skb__script_run_iter_next(skb__script_run_iter_t* iter, skb_range_t* run_range, uint8_t* run_script)
{
	if (iter->pos == iter->end)
		return false;

	run_range->start = iter->pos;

	// Find continuous script range.
	uint8_t prev_script = iter->text_props[iter->pos].script;
	while (iter->pos < iter->end) {
		iter->pos++;
		const uint8_t script = iter->pos < iter->end ? iter->text_props[iter->pos].script : 0;
		if (prev_script != script)
			break;
		prev_script = script;
	}

	*run_script = prev_script;
	run_range->end = iter->pos;

	return true;
}


typedef struct skb__text_style_run_iter_t {
	skb_range_t range;
	int32_t content_run_idx;
	int32_t content_runs_end;
	const skb__content_run_t* content_runs;
	int32_t content_runs_count;
} skb__text_style_run_iter_t;

static skb__text_style_run_iter_t skb__text_style_run_iter_make(skb_range_t range, const skb__content_run_t* content_runs, int32_t content_runs_count)
{
	return (skb__text_style_run_iter_t) {
		.range = range,
		.content_run_idx = 0,
		.content_runs_end = content_runs_count,
		.content_runs = content_runs,
		.content_runs_count = content_runs_count,
	};
}

static bool skb__text_style_run_iter_next(skb__text_style_run_iter_t* iter, skb_range_t* range, int32_t* range_content_run_idx)
{
	if (iter->content_run_idx == iter->content_runs_end)
		return false;

	while (iter->content_run_idx < iter->content_runs_end) {
		const skb__content_run_t* attributes = &iter->content_runs[iter->content_run_idx];
		if (attributes->text_range.start > iter->range.end) {
			iter->content_run_idx = iter->content_runs_end;
			return false;
		}
		const skb_range_t shaping_range = {
			.start = skb_maxi(iter->range.start, attributes->text_range.start),
			.end = skb_mini(iter->range.end, attributes->text_range.end),
		};
		iter->content_run_idx++;
		if (shaping_range.start < shaping_range.end) {
			*range = shaping_range;
			*range_content_run_idx = iter->content_run_idx - 1;
			return true;
		}
	}

	return false;
}


static int skb__bidi_run_cmp(const void* a, const void* b)
{
	const SBRun* run_a = a;
	const SBRun* run_b = b;
	return (int)run_a->offset - (int)run_b->offset;
}

static void skb__itemize_text_run(
	skb_layout_t* layout,
	skb_range_t text_range,
	int32_t content_run_idx,
	skb_attribute_set_t content_run_attributes,
	uint8_t script,
	skb_text_direction_t bidi_direction,
	uint8_t bidi_level,
	bool has_emoji)
{
	const uint8_t font_family = has_emoji ? SKB_FONT_FAMILY_EMOJI : skb_attributes_get_font_family(content_run_attributes, layout->params.attribute_collection);
	const skb_weight_t font_weight = skb_attributes_get_font_weight(content_run_attributes, layout->params.attribute_collection);
	const skb_style_t font_style = skb_attributes_get_font_style(content_run_attributes, layout->params.attribute_collection);
	const skb_stretch_t font_stretch = skb_attributes_get_font_stretch(content_run_attributes, layout->params.attribute_collection);
	const char* lang = skb_attributes_get_lang(content_run_attributes, layout->params.attribute_collection);
	const hb_language_t run_lang = hb_language_from_string(lang, -1);

	skb_font_handle_t fonts[32];
	int32_t fonts_count = skb_font_collection_match_fonts(
		layout->params.font_collection, hb_language_to_string(run_lang), script, font_family,
		font_weight, font_style, font_stretch,
		fonts, SKB_COUNTOF(fonts));

	if (fonts_count == 0) {
		// If not fonts found, try the font family's default font.
		fonts[0] = skb_font_collection_get_default_font(layout->params.font_collection, font_family);
		if (!fonts[0] && layout->params.font_collection->codepoint_fallback_func) {
			for (int32_t j = text_range.start; j < text_range.end && !fonts[0]; ++j) {
				const uint32_t codepoint = layout->text_props[j].flags & SKB_TEXT_PROP_CONTROL ? 32 : layout->text[j];
				const skb_font_handle_t resolved = layout->params.font_collection->codepoint_fallback_func(
					layout->params.font_collection, hb_language_to_string(run_lang), codepoint,
					font_family, layout->params.font_collection->codepoint_fallback_context);
				if (skb_font_collection_font_has_codepoint(layout->params.font_collection, resolved, codepoint))
					fonts[0] = resolved;
			}
		}
		// If still not found, there's nothing we can do, so continue to next run.
		if (!fonts[0])
			return;
		fonts_count++;
	}

	// Split run based on which font can be used.
	int32_t font_run_start = text_range.start;
	skb_font_handle_t cur_font_handle = 0;
	bool coverage_fallback_requested = false;

	for (int32_t j = text_range.start; j < text_range.end; j++) {
		// Treat control characters are space for font selection, since fonts dont have glyphs for control chars.
		// Missing glyph would break runs, and cause missing glyphs. During rendering we do treat control chars as spaces too.
		const uint32_t codepoint = layout->text_props[j].flags & SKB_TEXT_PROP_CONTROL ? 32 : layout->text[j];
		skb_font_handle_t font_handle = cur_font_handle;
		// A symbol fallback must not take over later ordinary text just
		// because it also covers Latin. Reconsider font preference at
		// grapheme boundaries, without splitting a combining sequence
		// that only the current fallback can render in full.
		const bool grapheme_start = j == text_range.start || (layout->text_props[j - 1].flags & SKB_TEXT_PROP_GRAPHEME_BREAK);
		const bool current_covers = skb_font_collection_font_has_codepoint(layout->params.font_collection, cur_font_handle, codepoint);
		if (grapheme_start || !current_covers) {
			for (int32_t k = 0; k < fonts_count; k++) {
				if (!skb_font_collection_font_has_codepoint(layout->params.font_collection, fonts[k], codepoint))
					continue;
				bool covers_grapheme = true;
				if (grapheme_start && current_covers && fonts[k] != cur_font_handle) {
					for (int32_t mark = j + 1; mark < text_range.end && !(layout->text_props[mark - 1].flags & SKB_TEXT_PROP_GRAPHEME_BREAK); mark++) {
						const uint32_t next = layout->text_props[mark].flags & SKB_TEXT_PROP_CONTROL ? 32 : layout->text[mark];
						if (!skb_font_collection_font_has_codepoint(layout->params.font_collection, fonts[k], next)) {
							covers_grapheme = false;
							break;
						}
					}
				}
				if (covers_grapheme) {
					font_handle = fonts[k];
					break;
				}
			}
		}
		// Script coverage does not imply coverage of every character (e.g. Hangul
		// Jamo versus syllables). Resolve an on-demand fallback for missing glyphs.
		if (!skb_font_collection_font_has_codepoint(layout->params.font_collection, font_handle, codepoint)
			&& !coverage_fallback_requested && layout->params.font_collection->fallback_func) {
			coverage_fallback_requested = true;
			if (layout->params.font_collection->fallback_func(layout->params.font_collection,
				hb_language_to_string(run_lang), script, font_family, layout->params.font_collection->fallback_context)) {
				int32_t refreshed_count = skb_font_collection_match_fonts(layout->params.font_collection,
					hb_language_to_string(run_lang), script, font_family, font_weight, font_style, font_stretch,
					fonts, SKB_COUNTOF(fonts));
				if (refreshed_count > 0) fonts_count = refreshed_count;
				for (int32_t k = 0; k < fonts_count; k++) {
					if (skb_font_collection_font_has_codepoint(layout->params.font_collection, fonts[k], codepoint)) {
						font_handle = fonts[k];
						break;
					}
				}
			}
		}
		if (!skb_font_collection_font_has_codepoint(layout->params.font_collection, font_handle, codepoint)
			&& layout->params.font_collection->codepoint_fallback_func) {
			const skb_font_handle_t resolved = layout->params.font_collection->codepoint_fallback_func(
				layout->params.font_collection, hb_language_to_string(run_lang), codepoint,
				font_family, layout->params.font_collection->codepoint_fallback_context);
			if (skb_font_collection_font_has_codepoint(layout->params.font_collection, resolved, codepoint))
				font_handle = resolved;
		}
		// If no font supports the codepoint, arbitrarily pick the first one, so that we get at least invalid glyphs as output.
		if (!font_handle)
			font_handle = fonts[0];

		if (font_handle && font_handle != cur_font_handle) {
			// Close the run so far.
			if (j > font_run_start) {
				SKB_ARRAY_RESERVE(layout->shaping_runs, layout->shaping_runs_count + 1);
				skb__shaping_run_t* shaping_run = &layout->shaping_runs[layout->shaping_runs_count++];
				SKB_ZERO_STRUCT(shaping_run);
				shaping_run->script = script;
				shaping_run->text_range.start = font_run_start;
				shaping_run->text_range.end = j;
				shaping_run->direction = (uint8_t)bidi_direction;
				shaping_run->is_emoji = has_emoji;
				shaping_run->content_run_idx = content_run_idx;
				shaping_run->font_handle = cur_font_handle;
				shaping_run->bidi_level = bidi_level;
			}

			font_run_start = j;
			cur_font_handle = font_handle;
		}
	}

	// Close last run.
	if (cur_font_handle) {
		if (text_range.end > font_run_start) {
			SKB_ARRAY_RESERVE(layout->shaping_runs, layout->shaping_runs_count + 1);
			skb__shaping_run_t* shaping_run = &layout->shaping_runs[layout->shaping_runs_count++];
			SKB_ZERO_STRUCT(shaping_run);
			shaping_run->script = script;
			shaping_run->text_range.start = font_run_start;
			shaping_run->text_range.end = text_range.end;
			shaping_run->direction = (uint8_t)bidi_direction;
			shaping_run->is_emoji = has_emoji;
			shaping_run->content_run_idx = content_run_idx;
			shaping_run->font_handle = cur_font_handle;
			shaping_run->bidi_level = bidi_level;
		}
	}
}

static void skb__itemize_bidi_run(
	skb__layout_build_context_t* build_context,
	skb_layout_t* layout,
	skb_range_t bidi_range,
	skb_text_direction_t bidi_direction,
	uint8_t bidi_level,
	bool is_pure_ascii)
{
	// Split bidi runs at shaping style span boundaries.
	skb__text_style_run_iter_t style_iter = skb__text_style_run_iter_make(bidi_range, layout->content_runs, layout->content_runs_count);

	skb_range_t style_range = {0};
	int32_t content_run_idx = 0;
	while (skb__text_style_run_iter_next(&style_iter, &style_range, &content_run_idx)) {
		const skb__content_run_t* content_run = &layout->content_runs[content_run_idx];
		const skb_attribute_set_t content_run_attributes = skb__get_run_attributes(layout, content_run->attributes_range);

		if (content_run->type == SKB_CONTENT_RUN_OBJECT || content_run->type == SKB_CONTENT_RUN_ICON) {
			// Object or icon run.
			SKB_ARRAY_RESERVE(layout->shaping_runs, layout->shaping_runs_count + 1);
			skb__shaping_run_t* shaping_run = &layout->shaping_runs[layout->shaping_runs_count++];
			SKB_ZERO_STRUCT(shaping_run);
			shaping_run->script = layout->text_props[style_range.start].script;
			shaping_run->text_range = style_range;
			shaping_run->direction = (uint8_t)bidi_direction;
			shaping_run->is_emoji = false;
			shaping_run->content_run_idx = content_run_idx;
			shaping_run->font_handle = 0;
			shaping_run->bidi_level = bidi_level;
		} else if (is_pure_ascii) {
			skb__itemize_text_run(layout, style_range, content_run_idx, content_run_attributes, SBScriptLATN, bidi_direction, bidi_level, false);
		} else {
			// Text

			// Split the style run into runs of same script.
			skb__script_run_iter_t script_iter = skb__script_run_iter_make(style_range, layout->text_props);

			skb_range_t script_range = {0};
			uint8_t script = 0;

			while (skb__script_run_iter_next(&script_iter, &script_range, &script)) {
				// Split script range into sequences of emojis or text.
				skb_emoji_run_iterator_t emoji_iter = skb_emoji_run_iterator_make(script_range, layout->text, build_context->emoji_types_buffer);
				skb_range_t text_range = {0};
				bool has_emoji = false;
				while (skb_emoji_run_iterator_next(&emoji_iter, &text_range, &has_emoji)) {
					skb__itemize_text_run(layout, text_range, content_run_idx, content_run_attributes, script, bidi_direction, bidi_level, has_emoji);
				}
			}
		}
	}
}

static void skb__itemize(skb__layout_build_context_t* build_context, skb_layout_t* layout)
{
	const skb_text_direction_t base_direction = skb_attributes_get_text_base_direction(layout->params.layout_attributes, layout->params.attribute_collection);

	if (!layout->text_count) {
		// Make sure we update resolved direction even if there's no text.
		layout->resolved_direction = (base_direction == SKB_DIRECTION_RTL) ? SKB_DIRECTION_RTL : SKB_DIRECTION_LTR;
		return;
	}

	// Fast path for pure ASCII (0x20..0x7E plus '\n') with non-RTL base direction:
	// every codepoint resolves to Latin script, LTR direction, and non-emoji.
	// In UAX #9, '\n' (0x0A) is a paragraph separator (B), so each paragraph ends right after '\n'.
	if (base_direction != SKB_DIRECTION_RTL && skb__is_pure_ascii_with_lf(layout->text, layout->text_count)) {
		layout->resolved_direction = SKB_DIRECTION_LTR;
		for (int32_t i = 0; i < layout->text_count; i++)
			layout->text_props[i].script = SBScriptLATN;
		build_context->emoji_types_buffer = NULL;
		int32_t para_start = 0;
		while (para_start < layout->text_count) {
			int32_t para_end = para_start;
			while (para_end < layout->text_count) {
				const uint32_t c = layout->text[para_end++];
				if (c == '\n')
					break;
			}
			const skb_range_t para_range = { .start = para_start, .end = para_end };
			skb__itemize_bidi_run(build_context, layout, para_range, SKB_DIRECTION_LTR, 0, true);
			para_start = para_end;
		}
		return;
	}

	SBLevel base_level = SBLevelDefaultLTR;
	if (base_direction == SKB_DIRECTION_RTL)
		base_level = 1;
	else if (base_direction == SKB_DIRECTION_LTR)
		base_level = 0;

	SBCodepointSequence codepoint_seq = { SBStringEncodingUTF32, layout->text, layout->text_count };

	// Resolve scripts for codepoints.
	SBScriptLocatorRef script_locator = SBScriptLocatorCreate();
	SBScriptLocatorLoadCodepoints(script_locator, &codepoint_seq);
	while (SBScriptLocatorMoveNext(script_locator)) {
		const SBScriptAgent* agent = SBScriptLocatorGetAgent(script_locator);
		const int32_t run_start = (int32_t)agent->offset;
		const int32_t run_end = (int32_t)(agent->offset + agent->length);
		for (int32_t i = run_start; i < run_end; i++)
			layout->text_props[i].script = agent->script;
	}
	SBScriptLocatorRelease(script_locator);

	// Special case, the text starts with common script, look forward to find the first non-implicit script.
	if (layout->text_count && layout->text_props[0].script == SB_SCRIPT_COMMON) {
		uint8_t prev_script = SBScriptLATN; // Fallback to latin as backup.
		int32_t run_end = 0;
		while (run_end < layout->text_count) {
			if (layout->text_props[run_end].script != SB_SCRIPT_INHERITED && layout->text_props[run_end].script != SB_SCRIPT_COMMON) {
				prev_script = layout->text_props[run_end].script;
				break;
			}
			run_end++;
		}
		for (int32_t i = 0; i < run_end; i++)
			layout->text_props[i].script = prev_script;
	}
	// Inherited and common scripts get resolved to the previous script type.
	for (int32_t i = 1; i < layout->text_count; i++) {
		if (layout->text_props[i].script == SB_SCRIPT_INHERITED || layout->text_props[i].script == SB_SCRIPT_COMMON) {
			layout->text_props[i].script = layout->text_props[i - 1].script;
		}
	}

	build_context->emoji_types_buffer = SKB_TEMP_ALLOC(build_context->temp_alloc, uint8_t, layout->text_count);

	// Iterate over the text until we have processed all paragraphs.
	SBAlgorithmRef bidi_algorithm = SBAlgorithmCreate(&codepoint_seq);
	int32_t paragraph_start = 0;
	while (paragraph_start < layout->text_count) {
		const SBParagraphRef bidi_paragraph = SBAlgorithmCreateParagraph(bidi_algorithm, paragraph_start, INT32_MAX, base_level);
		const int32_t paragraph_length = (int32_t)SBParagraphGetLength(bidi_paragraph);

		// The overal text direction is taken from the first paragraph.
		if (paragraph_start == 0)
			layout->resolved_direction = (SBParagraphGetBaseLevel(bidi_paragraph) & 1) ? SKB_DIRECTION_RTL : SKB_DIRECTION_LTR;

		// Iterate over all the bidi runs.
		const SBLineRef bidi_line = SBParagraphCreateLine(bidi_paragraph, paragraph_start, paragraph_length);
		const SBRun* bidi_line_runs = SBLineGetRunsPtr(bidi_line);
		const int32_t bidi_line_runs_count = (int32_t)SBLineGetRunCount(bidi_line);

		// Sort runs back to logical order.
		qsort((SBRun*)bidi_line_runs, bidi_line_runs_count, sizeof(SBRun), skb__bidi_run_cmp);

		for (int32_t i = 0; i < bidi_line_runs_count; ++i) {
			const SBRun* bidi_run = &bidi_line_runs[i];
			const skb_range_t bidi_range = { .start = (int32_t)bidi_run->offset, .end = (int32_t)(bidi_run->offset + bidi_run->length) };
			const skb_text_direction_t bidi_direction = (bidi_run->level & 1) ? SKB_DIRECTION_RTL : SKB_DIRECTION_LTR;

			skb__itemize_bidi_run(build_context, layout, bidi_range, bidi_direction, bidi_run->level, false);
		}

		SBLineRelease(bidi_line);
		SBParagraphRelease(bidi_paragraph);

		paragraph_start += paragraph_length;
	}

	SBAlgorithmRelease(bidi_algorithm);
}


//
// Shaping
//

enum {
	SKB_MAX_FEATURES = 32,
};

static void skb__add_font_feature(hb_feature_t* features, int32_t* features_count, hb_tag_t tag, uint32_t value)
{
	if (*features_count >= SKB_MAX_FEATURES)
		return;

	features[*features_count] = (hb_feature_t) {
		.tag = tag,
		.value = value,
		.start = HB_FEATURE_GLOBAL_START,
		.end = HB_FEATURE_GLOBAL_END,
	};
	*features_count = *features_count + 1;
}

static void skb__collect_font_features(const skb_attribute_set_t attributes, const skb_attribute_collection_t* collection, hb_feature_t* features, int32_t* features_count)
{
	const skb_attribute_t* results[SKB_MAX_FEATURES];
	const int32_t count = skb_attributes_get_by_kind(SKB_ATTRIBUTE_FONT_FEATURE, attributes, collection, results, SKB_MAX_FEATURES);

	for (int32_t i = 0; i < count; i++)
		skb__add_font_feature(features, features_count, results[i]->font_feature.tag, results[i]->font_feature.value);
}

static void skb__shape_run(
	skb__layout_build_context_t* build_context,
	skb_layout_t* layout,
	skb__shaping_run_t* shaping_run,
	const skb__content_run_t* content_run,
	hb_buffer_t* buffer,
	const skb_font_handle_t* fonts,
	int32_t fonts_count,
	int32_t font_idx)
{
	assert(fonts_count > 0);

	const skb_attribute_set_t content_run_attributes = skb__get_run_attributes(layout, content_run->attributes_range);

	const char* lang = skb_attributes_get_lang(content_run_attributes, layout->params.attribute_collection);
	const float letter_spacing = skb_attributes_get_letter_spacing(content_run_attributes, layout->params.attribute_collection);

	const skb_font_t* font = skb_font_collection_get_font(layout->params.font_collection, fonts[font_idx]);
	if (!font)
		return;

	// Cache font size as it is used a lot.
	const float initial_font_size = skb_attributes_get_font_size(content_run_attributes, layout->params.attribute_collection);
	float font_size = initial_font_size;
	skb_attribute_font_size_scaling_t font_size_scaling = skb_attributes_get_font_size_scaling(content_run_attributes, layout->params.attribute_collection);
	if (font_size_scaling.type == SKB_FONT_SIZE_SCALING_NORMAL) {
		font_size *= skb_absf(font_size_scaling.scale);
	} else if (font_size_scaling.type == SKB_FONT_SIZE_SCALING_SUBSCRIPT) {
		font_size *= font->metrics.subscript_scale;
	} else if (font_size_scaling.type == SKB_FONT_SIZE_SCALING_SUPERSCRIPT) {
		font_size *= font->metrics.superscript_scale;
	}

	// Calculate baseline offset here, since we have the original size already looked up.
	skb_attribute_baseline_shift_t baseline_shift = skb_attributes_get_baseline_shift(content_run_attributes, layout->params.attribute_collection);
	float baseline_offset = 0.f;
	if (baseline_shift.type == SKB_BASELINE_SHIFT_ABSOLUTE)
		baseline_offset = baseline_shift.offset;
	else if (baseline_shift.type == SKB_BASELINE_SHIFT_FONT_SIZE_RELATIVE) {
		baseline_offset = initial_font_size * baseline_shift.offset;
	} else if (baseline_shift.type == SKB_BASELINE_SHIFT_SUBSCRIPT) {
		baseline_offset = initial_font_size * font->metrics.subscript_offset;
	} else if (baseline_shift.type == SKB_BASELINE_SHIFT_SUPERSCRIPT) {
		baseline_offset = initial_font_size * font->metrics.superscript_offset;
	}

	hb_buffer_add_utf32(buffer, layout->text, layout->text_count, shaping_run->text_range.start, shaping_run->text_range.end - shaping_run->text_range.start);

	const hb_language_t hb_lang = hb_language_from_string(lang, -1);

	hb_buffer_set_direction(buffer, skb_is_rtl(shaping_run->direction) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
	hb_buffer_set_script(buffer, skb__sb_script_to_hb(shaping_run->script));
	hb_buffer_set_language(buffer, hb_lang);

	hb_feature_t features[SKB_MAX_FEATURES];
	int32_t features_count = 0;

	if (skb_absf(letter_spacing) > 0.01f) {
		// Disable ligatures when letter spacing is requested.
		skb__add_font_feature(features, &features_count, SKB_TAG_STR("clig"), 0); // Contextual ligatures
		skb__add_font_feature(features, &features_count, SKB_TAG_STR("dlig"), 0); // Discretionary ligatures
		skb__add_font_feature(features, &features_count, SKB_TAG_STR("rlig"), 0); // Required ligatures
		skb__add_font_feature(features, &features_count, SKB_TAG_STR("liga"), 0); // Standard ligatures
		skb__add_font_feature(features, &features_count, SKB_TAG_STR("hlig"), 0); // Historical ligatures
	}

	// Collect font features from attributes.
 	skb__collect_font_features(content_run_attributes, layout->params.attribute_collection, features, &features_count);

	hb_buffer_flags_t flags = HB_BUFFER_FLAG_DEFAULT;
	if (shaping_run->text_range.start == 0)
		flags |= HB_BUFFER_FLAG_BOT;
	if (shaping_run->text_range.end == layout->text_count)
		flags |= HB_BUFFER_FLAG_EOT;
	hb_buffer_set_flags(buffer, flags);

	hb_shape(font->hb_font, buffer, features, features_count);

	const int32_t glyph_count = (int32_t)hb_buffer_get_length(buffer);
	const hb_glyph_info_t* glyph_info = hb_buffer_get_glyph_infos(buffer, NULL);
	const hb_glyph_position_t* glyph_pos = hb_buffer_get_glyph_positions(buffer, NULL);

	// Get info about regular space character, we'll use it for control characters.
	hb_codepoint_t space_gid = 0;
	hb_font_get_glyph (font->hb_font, 0x20 /*space*/, 0, &space_gid);
	hb_position_t space_x_advance = hb_font_get_glyph_h_advance(font->hb_font, space_gid);

	const float scale = font_size * font->upem_scale;

	// Reserve space for the glyphs.
	SKB_ARRAY_RESERVE(layout->glyphs, layout->glyphs_count + glyph_count);
	SKB_ARRAY_RESERVE(layout->clusters, layout->clusters_count + glyph_count);

	shaping_run->font_size = font_size;
	shaping_run->has_baseline_shift = skb_absf(baseline_offset) > 1e-6f;
	shaping_run->glyph_range.start = layout->glyphs_count;
	shaping_run->cluster_range.start = layout->clusters_count;

	// Iterate clusters
	for (int32_t i = 0; i < glyph_count; ) {
		const bool is_control = (layout->text_props[glyph_info[i].cluster].flags & SKB_TEXT_PROP_CONTROL);

		// Figure out cluster of glyphs matching cluster of codepoints. This can be e.g. a ligature matching multiple graphemes, or glyph combination that matches a grapheme cluster.
		int32_t glyph_start = i;
		int32_t glyph_end = i;
		int32_t text_start = 0;
		int32_t text_end = 0;

		// Merge \r\n into one glyph.
		if ((i+1) < glyph_count && layout->text[glyph_info[i].cluster] == SKB_CHAR_CARRIAGE_RETURN && layout->text[glyph_info[i+1].cluster] == SKB_CHAR_LINE_FEED) {
			glyph_start = i+1;
			glyph_end = i+1;
			text_start = (int32_t)glyph_info[i].cluster;
			text_end = (int32_t)glyph_info[i+1].cluster + 1;
			assert(is_control);
		} else {
			// Find current cluster boundary.
			const uint32_t cluster = glyph_info[i].cluster;
			while ((glyph_end+1) < glyph_count && glyph_info[glyph_end+1].cluster == cluster)
				glyph_end++;

			// Figure out the section of text that belongs to this grapheme cluster.
			if (skb_is_rtl(shaping_run->direction)) {
				text_start = (int32_t)glyph_info[glyph_end].cluster;
				text_end = (glyph_start > 0) ? (int32_t)glyph_info[glyph_start-1].cluster : shaping_run->text_range.end;
			} else {
				text_start = (int32_t)glyph_info[glyph_start].cluster;
				text_end = (glyph_end+1 < glyph_count) ? (int32_t)glyph_info[glyph_end+1].cluster : shaping_run->text_range.end;
			}
		}
		assert(text_end >= text_start);

		skb_cluster_t* cluster = &layout->clusters[layout->clusters_count++];
		cluster->text_offset = text_start;
		cluster->text_count = (uint8_t)skb_clampi(text_end - text_start, 0, 255);
		cluster->glyphs_offset = layout->glyphs_count;
		cluster->glyphs_count = (uint8_t)skb_clampi(glyph_end + 1 - glyph_start, 0, 255);

		// Add glyphs
		for (int32_t j = glyph_start; j <= glyph_end; j++) {
			skb_glyph_t* glyph = &layout->glyphs[layout->glyphs_count++];

			if (is_control) {
				// Replace with space character to avoid showing invalid glyph.
				glyph->gid = (uint16_t)space_gid;
				glyph->offset_x = 0.f;
				glyph->offset_y = 0.f;
				glyph->advance_x = (float)space_x_advance * scale;
			} else {
				assert(glyph_info[j].codepoint <= 0xffff);
				glyph->gid = (uint16_t)glyph_info[j].codepoint;
				glyph->offset_x = (float)glyph_pos[j].x_offset * scale;
				glyph->offset_y = -(float)glyph_pos[j].y_offset * scale + baseline_offset;
				glyph->advance_x = (float)glyph_pos[j].x_advance * scale;
			}
		}

		i = glyph_end + 1;
	}

	shaping_run->glyph_range.end = layout->glyphs_count;
	shaping_run->cluster_range.end = layout->clusters_count;

	// Reverse clusters to be in logical order
	if (skb_is_rtl(shaping_run->direction)) {
		int32_t i = shaping_run->cluster_range.start;
		int32_t j = shaping_run->cluster_range.end - 1;
		while (i < j) {
			skb_cluster_t tmp = layout->clusters[i];
			layout->clusters[i] = layout->clusters[j];
			layout->clusters[j] = tmp;
			i++;
			j--;
		}
	}

	// Set cluster idx for each glyph.
	for (int32_t i = shaping_run->cluster_range.start; i < shaping_run->cluster_range.end; i++) {
		const skb_cluster_t* cluster = &layout->clusters[i];
		for (int32_t j = 0; j < cluster->glyphs_count; j++)
			layout->glyphs[cluster->glyphs_offset + j].cluster_idx = i;
	}
}

//
// Line Layout
//

static float skb_calculate_line_height(skb_attribute_line_height_t attr_line_height, const skb_font_t* font, float font_size)
{
	const float ascender = font->metrics.ascender * font_size;
	const float descender = font->metrics.descender * font_size;

	if (attr_line_height.type == SKB_LINE_HEIGHT_NORMAL)
		return -ascender + descender;
	if (attr_line_height.type == SKB_LINE_HEIGHT_METRICS_RELATIVE)
		return (-ascender + descender) * attr_line_height.height;
	if (attr_line_height.type == SKB_LINE_HEIGHT_FONT_SIZE_RELATIVE)
		return font_size * attr_line_height.height;
	// SKB_LINE_HEIGHT_ABSOLUTE
	return attr_line_height.height;
}

static float skb__calc_run_end_whitespace(const skb_layout_t* layout, skb_range_t run_range)
{
	if (run_range.start == run_range.end)
		return 0.f;

	const bool layout_is_rtl = skb_is_rtl(layout->resolved_direction);

	float whitespace_width = 0.f;

	if (layout_is_rtl) {
		// Prune space used by whitespace or control characters.
		const skb_layout_run_t* start_run = &layout->layout_runs[run_range.start];
		for (int32_t gi = start_run->glyph_range.start; gi < start_run->glyph_range.end; gi++) {
			const skb_glyph_t glyph = skb__layout_shape_glyph_at(layout, gi);
			const skb_cluster_t cluster = skb__layout_cluster_at(layout, glyph.cluster_idx);
			if (cluster.text_count > 0) {
				if ((skb__layout_text_property_at(layout, cluster.text_offset).flags & SKB_TEXT_PROP_WHITESPACE) || (skb__layout_text_property_at(layout, cluster.text_offset).flags & SKB_TEXT_PROP_CONTROL))
					whitespace_width += glyph.advance_x;
				else
					break;
			}
		}
	} else {
		// Prune space used by whitespace or control characters.
		const skb_layout_run_t* end_run = &layout->layout_runs[run_range.end - 1];
		for (int32_t gi = end_run->glyph_range.end-1; gi >= end_run->glyph_range.start; gi--) {
			const skb_glyph_t glyph = skb__layout_shape_glyph_at(layout, gi);
			const skb_cluster_t cluster = skb__layout_cluster_at(layout, glyph.cluster_idx);
			if (cluster.text_count > 0) {
				if ((skb__layout_text_property_at(layout, cluster.text_offset).flags & SKB_TEXT_PROP_WHITESPACE) || (skb__layout_text_property_at(layout, cluster.text_offset).flags & SKB_TEXT_PROP_CONTROL))
					whitespace_width += glyph.advance_x;
				else
					break;
			}
		}
	}

	return whitespace_width;
}

static void skb__calc_run_range_end_points(const skb_layout_t* layout, const skb_layout_line_t* line, skb_range_t run_range, float* start_x, float* end_x)
{
	*start_x = 0.f;
	*end_x = 0.f;

	if (run_range.start == run_range.end)
		return;

	const skb_layout_run_t* first_run = &layout->layout_runs[run_range.start];
	const skb_glyph_t* first_glyph = &layout->glyphs[first_run->glyph_range.start];

	const skb_layout_run_t* last_run = &layout->layout_runs[run_range.end - 1];
	const skb_glyph_t* last_glyph = &layout->glyphs[last_run->glyph_range.end - 1];

	*start_x = first_glyph->offset_x;
	*end_x = last_glyph->offset_x + last_glyph->advance_x;

	const bool layout_is_rtl = skb_is_rtl(layout->resolved_direction);

	if ((layout_is_rtl && run_range.start == line->layout_run_range.start)
		|| (!layout_is_rtl && run_range.end == line->layout_run_range.end)) {
		// Prune white space if the run is end of line.
		float white_space = skb__calc_run_end_whitespace(layout, run_range);
		if (layout_is_rtl)
			*start_x += white_space;
		else
			*end_x -= white_space;
	}
}

// Prunes line end in visual order based on direction.
typedef struct skb__pruned_run_info_t {
	skb_font_handle_t font_handle;
	float font_size;
	skb_range_t attributes_range;
} skb__pruned_run_info_t;

static skb__pruned_run_info_t skb__prune_line_end(skb_layout_t* layout, skb_layout_line_t* line, float max_width)
{
	const bool remove_from_start = skb_is_rtl(layout->resolved_direction);
	bool is_line_end_whitespace = true;
	skb__pruned_run_info_t last_pruned_run_info = {0};

	while (line->layout_run_range.start < line->layout_run_range.end) {
		skb_layout_run_t* layout_run = remove_from_start ? &layout->layout_runs[line->layout_run_range.start] : &layout->layout_runs[line->layout_run_range.end - 1];
		// Do not remove list markers to keep wrapped line alignment consistent.
		if (layout_run->flags & SKB_LAYOUT_RUN_IS_LIST_MARKER)
			break;
		if (layout_run->cluster_range.start != layout_run->cluster_range.end) {
			// Clusters are in logical order, need to reverse if run is RTL, since we're removing in visual order.
			const bool run_remove_from_start = (remove_from_start ^ skb_is_rtl(layout_run->direction));
			const skb_cluster_t* cluster = run_remove_from_start ? &layout->clusters[layout_run->cluster_range.start] : &layout->clusters[layout_run->cluster_range.end - 1];
			// Stop when line fits in max width, and there's no white space at the end of the line.
			const float line_contents_width = line->bounds.width - line->padding_left - line->padding_right;
			const uint8_t text_flags = layout->text_props[cluster->text_offset].flags;
			if (line_contents_width <= max_width) {
				if ((text_flags & SKB_TEXT_PROP_WHITESPACE) == 0 && (text_flags & SKB_TEXT_PROP_CONTROL) == 0 && (text_flags & SKB_TEXT_PROP_PUNCTUATION) == 0)
					break;
			}

			if ((text_flags & SKB_TEXT_PROP_WHITESPACE) == 0 && (text_flags & SKB_TEXT_PROP_CONTROL) == 0)
				is_line_end_whitespace = false;

			// Remove cluster and all of it's glyphs.
			skb_range_t cluster_glyph_range = { . start = cluster->glyphs_offset, .end = cluster->glyphs_offset + cluster->glyphs_count };
			for (int32_t gi = cluster_glyph_range.start; gi < cluster_glyph_range.end; gi++) {
				const float advance_x = layout->glyphs[gi].advance_x;
				if (remove_from_start) {
					// If removing from start, we need to move the bounds too.
					line->bounds.x += advance_x;
					layout_run->bounds.x += advance_x;
				}
				line->bounds.width = skb_maxf(0.f, line->bounds.width - advance_x);
				layout_run->bounds.width = skb_maxf(0.f, layout_run->bounds.width - advance_x);

				if (is_line_end_whitespace) {
					// Eat white space as long as it's at the start of the line.
					if (remove_from_start)
						line->padding_left = skb_maxf(0.f, line->padding_left - advance_x);
					else
						line->padding_right = skb_maxf(0.f, line->padding_right - advance_x);
				}
			}

			// Remove glyph range
			if (cluster_glyph_range.start == layout_run->glyph_range.start)
				layout_run->glyph_range.start = cluster_glyph_range.end;
			else if (cluster_glyph_range.end == layout_run->glyph_range.end)
				layout_run->glyph_range.end = cluster_glyph_range.start;
			else
				assert(0); // Since we are removing cluster from front or back, we should be able to do the same for the glyphs.

			// Remove cluster
			if (run_remove_from_start)
				layout_run->cluster_range.start++;
			else
				layout_run->cluster_range.end--;
		}
		// Remove run if empty
		if (layout_run->cluster_range.start == layout_run->cluster_range.end) {
			if (layout_run->type == SKB_CONTENT_RUN_UTF8 || layout_run->type == SKB_CONTENT_RUN_UTF32) {
				last_pruned_run_info.font_handle = layout_run->font_handle;
				last_pruned_run_info.font_size = layout_run->font_size;
				last_pruned_run_info.attributes_range = layout_run->attributes_range;
			}

			if (remove_from_start) {
				// Removing from end, shift down.
				const int32_t move_count = layout_run->glyph_range.end - layout_run->glyph_range.start - 1;
				if (move_count > 0)
					memmove(&layout->layout_runs[layout_run->glyph_range.start], &layout->layout_runs[layout_run->glyph_range.start+1], move_count * sizeof(skb_layout_run_t));
			}
			line->layout_run_range.end--;
		}
	}

	return last_pruned_run_info;
}

static int32_t skb__get_text_run_before(const skb_layout_t* layout, int32_t cur_layout_run_idx)
{
	for (int32_t ri = cur_layout_run_idx - 1; ri >= 0; ri--) {
		const skb_layout_run_t* run = &layout->layout_runs[ri];
		if (run->type == SKB_CONTENT_RUN_UTF8 || run->type == SKB_CONTENT_RUN_UTF32)
			return ri;
	}
	return SKB_INVALID_INDEX;
}

static int32_t skb__get_text_run_after(const skb_layout_t* layout, int32_t cur_layout_run_idx)
{
	for (int32_t ri = cur_layout_run_idx + 1; ri < layout->layout_runs_count; ri++) {
		const skb_layout_run_t* run = &layout->layout_runs[ri];
		if (run->type == SKB_CONTENT_RUN_UTF8 || run->type == SKB_CONTENT_RUN_UTF32)
			return ri;
	}
	return SKB_INVALID_INDEX;
}

static void skb__reorder_runs(skb_layout_t* layout, skb_range_t layout_run_range)
{
	int32_t max_level = 0;
	int32_t min_odd_level = 255;
	for (int32_t i = layout_run_range.start; i < layout_run_range.end; i++) {
		int32_t level = layout->layout_runs[i].bidi_level;
		max_level = skb_maxi(max_level, level);
		if (level & 1)
			min_odd_level = skb_mini(min_odd_level, level);
	}

	for (int32_t level = max_level; level >= min_odd_level; level--) {
		for (int32_t i = layout_run_range.start; i < layout_run_range.end; i++) {
			if (layout->layout_runs[i].bidi_level >= level) {
				int32_t end = i + 1;
				while (end < layout_run_range.end && layout->layout_runs[end].bidi_level >= level)
					end++;

				int32_t j = i;
				int32_t k = end - 1;
				while (j < k) {
					skb_layout_run_t tmp = layout->layout_runs[j];
					layout->layout_runs[j] = layout->layout_runs[k];
					layout->layout_runs[k] = tmp;
					j++;
					k--;
				}

				i = end;
			}
		}
	}
}

static skb_layout_line_t* skb__add_line(skb_layout_t* layout)
{
	if (layout->lines_count > 0) {
		// Return last line if it's empty.
		skb_layout_line_t* last_line = &layout->lines[layout->lines_count - 1];
		if (last_line->layout_run_range.start == last_line->layout_run_range.end)
			return last_line;
	}

	// Allocate new line.
	SKB_ARRAY_RESERVE(layout->lines, layout->lines_count+1);
	skb_layout_line_t* line = &layout->lines[layout->lines_count++];
	SKB_ZERO_STRUCT(line);
	return line;
}

static void skb__update_glyph_range(const skb_layout_t* layout, skb_layout_run_t* layout_run)
{
	if (layout->shape_pieces_count) {
		// Indexed ASCII shapes have one glyph per logical cluster.
		layout_run->glyph_range = layout_run->cluster_range;
		return;
	}
	if (layout_run->cluster_range.start != layout_run->cluster_range.end) {
		// Clusters are kept in logical order while glyphs are kept in visual
		// order. For right-to-left text, the first and last logical clusters
		// can therefore be surrounded by glyphs from the clusters in between
		// (this happens when adjacent scripts share a font). Calculate the
		// complete range instead of assuming the endpoints describe it.
		int32_t glyph_start = INT32_MAX;
		int32_t glyph_end = 0;
		for (int32_t i = layout_run->cluster_range.start;
			i < layout_run->cluster_range.end; ++i) {
			const skb_cluster_t cluster = skb__layout_cluster_at(layout, i);
			glyph_start = skb_mini(glyph_start, cluster.glyphs_offset);
			glyph_end = skb_maxi(glyph_end, cluster.glyphs_offset + cluster.glyphs_count);
		}
		layout_run->glyph_range.start = glyph_start;
		layout_run->glyph_range.end = glyph_end;
	}
}

// Iterator to iterate over clusters of shaping runs.
typedef struct skb__shaping_run_cluster_iter_t {
	int32_t cluster_idx;		// Current cluster index
	int32_t cluster_end_idx;	// One past the last cluster in range.
	int32_t shaping_run_idx;	// Shaping run index
} skb__shaping_run_cluster_iter_t;

static skb__shaping_run_cluster_iter_t skb__shaping_run_cluster_iter_make(const skb_layout_t* layout)
{
	const skb_range_t cluster_range = layout->shaping_runs_count > 0 ? layout->shaping_runs[0].cluster_range : (skb_range_t){0};
	return (skb__shaping_run_cluster_iter_t) {
		.cluster_idx = cluster_range.start,
		.cluster_end_idx = cluster_range.end,
		.shaping_run_idx = 0,
	};
}

static bool skb__shaping_run_cluster_iter_is_valid(skb__shaping_run_cluster_iter_t* it, const skb_layout_t* layout)
{
	return it->shaping_run_idx < layout->shaping_runs_count;
}

static bool skb__shaping_run_cluster_iter_less(skb__shaping_run_cluster_iter_t* a, skb__shaping_run_cluster_iter_t* b)
{
	if (a->shaping_run_idx < b->shaping_run_idx)
		return true;
	if (a->shaping_run_idx == b->shaping_run_idx)
		return a->cluster_idx < b->cluster_idx;
	return false;
}

static bool skb__shaping_run_cluster_iter_equals(skb__shaping_run_cluster_iter_t* a, skb__shaping_run_cluster_iter_t* b)
{
	return a->shaping_run_idx == b->shaping_run_idx && a->cluster_idx == b->cluster_idx;
}

static void skb__shaping_run_cluster_iter_next(skb__shaping_run_cluster_iter_t* it, const skb_layout_t* layout)
{
	if (it->shaping_run_idx >= layout->shaping_runs_count)
		return;
	it->cluster_idx++;
	if (it->cluster_idx >= it->cluster_end_idx) {
		it->shaping_run_idx++;
		const skb_range_t cluster_range = (it->shaping_run_idx < layout->shaping_runs_count) ? layout->shaping_runs[it->shaping_run_idx].cluster_range : (skb_range_t){0};
		it->cluster_idx = cluster_range.start;
		it->cluster_end_idx = cluster_range.end;
	}
}

static skb_layout_run_t* skb__line_append_shaping_run(skb_layout_t* layout, skb_layout_line_t* line, skb_layout_run_t* cur_layout_run, const skb__shaping_run_t* shaping_run, skb_range_t cluster_range)
{
	assert(!skb_range_is_empty(cluster_range));

	// Try to append to current run.
	if (cur_layout_run) {
		// Note: we're not using script here as might cause too many splits e.g. for Hira/Hani sequences, which come from same font, but different script.
		// Text direction is important due to how cluster vs glyphs are arranged.
		if (shaping_run->direction == cur_layout_run->direction && shaping_run->font_handle == cur_layout_run->font_handle && shaping_run->content_run_idx == cur_layout_run->content_run_idx) {
			// Must be adjacent to the current run
			if (cluster_range.start == cur_layout_run->cluster_range.end) {
				cur_layout_run->cluster_range.end = cluster_range.end;
				skb__update_glyph_range(layout, cur_layout_run);
				SKB_SET_FLAG(cur_layout_run->flags, SKB_LAYOUT_RUN_HAS_END, cluster_range.end == shaping_run->cluster_range.end);
				return cur_layout_run;
			}
		}
	}

	SKB_ARRAY_RESERVE(layout->layout_runs, layout->layout_runs_count + 1);
	skb_layout_run_t* layout_run = &layout->layout_runs[layout->layout_runs_count++];
	SKB_ZERO_STRUCT(layout_run);

	if (line->layout_run_range.start == line->layout_run_range.end) {
		line->layout_run_range.start = layout->layout_runs_count - 1;
		line->layout_run_range.end = layout->layout_runs_count;
	} else {
		line->layout_run_range.end = layout->layout_runs_count;
	}
	assert(line->layout_run_range.end == layout->layout_runs_count);

	const skb__content_run_t* content_run = &layout->content_runs[shaping_run->content_run_idx];

	layout_run->type = content_run->type;
	layout_run->direction = shaping_run->direction;
	layout_run->bidi_level = shaping_run->bidi_level;
	layout_run->script = shaping_run->script;
	layout_run->content_run_idx = shaping_run->content_run_idx;
	layout_run->font_size = shaping_run->font_size;

	layout_run->attributes_range = content_run->attributes_range;
	layout_run->content_id = content_run->content_id;

	layout_run->cluster_range = cluster_range;
	skb__update_glyph_range(layout, layout_run);

	SKB_SET_FLAG(layout_run->flags, SKB_LAYOUT_RUN_HAS_START, cluster_range.start == shaping_run->cluster_range.start);
	SKB_SET_FLAG(layout_run->flags, SKB_LAYOUT_RUN_HAS_END, cluster_range.end == shaping_run->cluster_range.end);
	SKB_SET_FLAG(layout_run->flags, SKB_LAYOUT_RUN_HAS_BASELINE_SHIFT, shaping_run->has_baseline_shift);

	if (layout_run->type == SKB_CONTENT_RUN_OBJECT || layout_run->type == SKB_CONTENT_RUN_ICON) {
		if (layout_run->type == SKB_CONTENT_RUN_OBJECT)
			layout_run->object_data = content_run->content_data;
		else if (layout_run->type == SKB_CONTENT_RUN_ICON)
			layout_run->icon_handle = (skb_icon_handle_t)content_run->content_data;
	} else {
		layout_run->font_handle = shaping_run->font_handle;
	}

	return layout_run;
}

static skb_layout_run_t* skb__line_append_shaping_run_range(skb_layout_t* layout, skb_layout_line_t* line, skb_layout_run_t* cur_layout_run, skb__shaping_run_cluster_iter_t start_it, skb__shaping_run_cluster_iter_t end_it)
{
	const int32_t shaping_runs_count = end_it.shaping_run_idx - start_it.shaping_run_idx + 1;

	if (shaping_runs_count == 1) {
		const skb__shaping_run_t* shaping_run = &layout->shaping_runs[start_it.shaping_run_idx];
		skb_range_t cluster_range = {
			.start = start_it.cluster_idx,
			.end =  end_it.cluster_idx,
		};
		return skb__line_append_shaping_run(layout, line, cur_layout_run, shaping_run, cluster_range);
	}

	// Start
	const skb__shaping_run_t* start_shaping_run = &layout->shaping_runs[start_it.shaping_run_idx];
	skb_range_t start_cluster_range = {
		.start = start_it.cluster_idx,
		.end =  start_shaping_run->cluster_range.end,
	};
	cur_layout_run = skb__line_append_shaping_run(layout, line, cur_layout_run, start_shaping_run, start_cluster_range);

	// Middle
	for (int32_t i = start_it.shaping_run_idx + 1; i < end_it.shaping_run_idx; i++) {
		const skb__shaping_run_t* shaping_run = &layout->shaping_runs[i];
		cur_layout_run = skb__line_append_shaping_run(layout, line, cur_layout_run, shaping_run, shaping_run->cluster_range);
	}

	// End
	if (end_it.shaping_run_idx < layout->shaping_runs_count) {
		const skb__shaping_run_t* end_shaping_run = &layout->shaping_runs[end_it.shaping_run_idx];
		skb_range_t end_cluster_range = {
			.start = end_shaping_run->cluster_range.start,
			.end =  end_it.cluster_idx,
		};
		if (!skb_range_is_empty(end_cluster_range))
			cur_layout_run = skb__line_append_shaping_run(layout, line, cur_layout_run, end_shaping_run, end_cluster_range);
	}

	return cur_layout_run;
}

static float skb__get_cluster_width(const skb_layout_t* layout, int32_t shaping_run_idx, int32_t cluster_idx)
{
	const skb_cluster_t cluster = skb__layout_cluster_at(layout, cluster_idx);

	float cluster_width = 0.f;
	for (int32_t gi = 0; gi < cluster.glyphs_count; gi++)
		cluster_width += skb__layout_shape_glyph_at(layout, cluster.glyphs_offset + gi).advance_x;

	// Include run padding at the extrema.
	const skb__shaping_run_t* shaping_run = &layout->shaping_runs[shaping_run_idx];
	if (cluster_idx == shaping_run->cluster_range.start) {
		cluster_width += shaping_run->padding_start;
	}
	if (cluster_idx == shaping_run->cluster_range.end - 1) {
		cluster_width += shaping_run->padding_end;
	}

	return cluster_width;
}

enum { SKB_MAX_COUNTER_GLYPH_COUNT = 8 };

static void skb__reverse(uint32_t* glyph_ids, int32_t count)
{
	for (int j = 0, k = count - 1; j < k; j++, k--) {
		uint32_t temp = glyph_ids[j];
		glyph_ids[j] = glyph_ids[k];
		glyph_ids[k] = temp;
	}
}

// Based on CSS counters - https://drafts.csswg.org/css-counter-styles-3/#numeric-system
static int32_t skb__construct_counter_numeric(int32_t value, const uint32_t* symbols, int32_t symbols_count, uint32_t* codepoints)
{
	value = skb_maxi(0, value);

	int32_t count = 0;
	if (value == 0) {
		codepoints[count++] = symbols[0];
	} else {
		while (value != 0 && count < SKB_MAX_COUNTER_GLYPH_COUNT - 1) {
			codepoints[count++] = symbols[value % symbols_count];
			value /= symbols_count;
		}
	}
	skb__reverse(codepoints, count);

	return count;
}

// Based on CSS counters - https://drafts.csswg.org/css-counter-styles-3/#alphabetic-system
static int32_t skb__construct_counter_alphabetic(int32_t value, const uint32_t* symbols, int32_t symbols_count, uint32_t* codepoints)
{
	value = skb_maxi(0, value);

	int32_t count = 0;
	while (value != 0 && count < SKB_MAX_COUNTER_GLYPH_COUNT - 1) {
		value = skb_maxi(0, value - 1);
		codepoints[count++] = symbols[value % symbols_count];
		value /= symbols_count;
	}
	skb__reverse(codepoints, count);

	return count;
}

static void skb__line_append_list_marker_run(skb_layout_t* layout, skb_layout_line_t* line, const skb_attribute_list_marker_t* list_marker)
{
	const bool layout_is_rtl = skb_is_rtl(layout->resolved_direction);

	// Get the font to use from the layout/paragraph attributes.
	const uint8_t font_family = skb_attributes_get_font_family(layout->params.layout_attributes, layout->params.attribute_collection);
	const float font_size = skb_attributes_get_font_size(layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_font_handle_t font_handle = skb_font_collection_get_default_font(layout->params.font_collection, font_family);
	if (!font_handle)
		return;
	const skb_font_t* font = skb_font_collection_get_font(layout->params.font_collection, font_handle);
	assert(font);
	const uint8_t script = SBScriptLATN;
	const skb_baseline_t baseline_align = skb_attributes_get_baseline_align(layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_baseline_set_t baseline_set = skb_font_get_baseline_set(layout->params.font_collection, font_handle, layout->resolved_direction, script, font_size);

	const float baseline = -baseline_set.baselines[baseline_align];
	const float ref_baseline = baseline_set.alphabetic - baseline_set.baselines[baseline_align];

	int32_t marker_glyph_count = 0;
	hb_codepoint_t marker_glyph_ids[SKB_MAX_COUNTER_GLYPH_COUNT] = {0};

	if (list_marker->style == SKB_LIST_MARKER_CODEPOINT) {
		if (hb_font_get_glyph(font->hb_font, list_marker->codepoint, 0, &marker_glyph_ids[0]))
			marker_glyph_count = 1;
	} else {
		uint32_t marker_codepoints[SKB_MAX_COUNTER_GLYPH_COUNT] = {0};
		int32_t marker_codepoints_count = 0;
		if (list_marker->style == SKB_LIST_MARKER_COUNTER_DECIMAL) {
			const uint32_t pattern[] = { '0', '1', '2', '3', '4', '5', '6', '7', '8', '9' };
			const int32_t pattern_count = SKB_COUNTOF(pattern);
			marker_codepoints_count = skb__construct_counter_numeric(layout->params.list_marker_counter+1, pattern, pattern_count, marker_codepoints);
		} else if (list_marker->style == SKB_LIST_MARKER_COUNTER_LOWER_LATIN) {
			const uint32_t pattern[] = { 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z' };
			const int32_t pattern_count = SKB_COUNTOF(pattern);
			marker_codepoints_count = skb__construct_counter_alphabetic(layout->params.list_marker_counter+1, pattern, pattern_count, marker_codepoints);
		} else if (list_marker->style == SKB_LIST_MARKER_COUNTER_UPPER_LATIN) {
			const uint32_t pattern[] = { 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z' };
			const int32_t pattern_count = SKB_COUNTOF(pattern);
			marker_codepoints_count = skb__construct_counter_alphabetic(layout->params.list_marker_counter+1, pattern, pattern_count, marker_codepoints);
		}

		// Suffix
		assert(marker_codepoints_count < SKB_MAX_COUNTER_GLYPH_COUNT-1);
		const uint32_t suffix = '.';
		if (layout_is_rtl) {
			for (int32_t i = marker_codepoints_count; i > 0; i--)
				marker_codepoints[i] = marker_codepoints[i-1];
			marker_codepoints[0] = suffix;
			marker_codepoints_count++;
		} else {
			marker_codepoints[marker_codepoints_count++] = suffix;
		}

		// Convert codepoints to glyph ids.
		for (int32_t i = 0; i < marker_codepoints_count; i++) {
			if (hb_font_get_glyph(font->hb_font, marker_codepoints[i], 0, &marker_glyph_ids[marker_glyph_count]))
				marker_glyph_count++;
		}
	}

	if (!marker_glyph_count)
		return;

	// Calculate advances
	const float scale = font_size * font->upem_scale;
	float total_x_advance = 0.f;

	float marker_glyph_advance[SKB_MAX_COUNTER_GLYPH_COUNT] = {0};
	skb_vec2_t marker_glyph_offset[SKB_MAX_COUNTER_GLYPH_COUNT] = {0};

	for (int32_t i = 0; i < marker_glyph_count; i++) {
		marker_glyph_advance[i] = (float)hb_font_get_glyph_h_advance(font->hb_font, marker_glyph_ids[i]) * scale;

		hb_position_t x, y;
		if (hb_font_get_glyph_h_origin (font->hb_font, marker_glyph_ids[i], &x, &y)) {
			marker_glyph_offset[i].x = x * scale;
			marker_glyph_offset[i].y = y * scale;
		} else {
			marker_glyph_offset[i] = (skb_vec2_t){0};
		}

		total_x_advance += marker_glyph_advance[i];
	}

	// Place the marker glyphs.
	SKB_ARRAY_RESERVE(layout->layout_runs, layout->layout_runs_count + 1);
	skb_layout_run_t* layout_run = &layout->layout_runs[layout->layout_runs_count++];
	SKB_ZERO_STRUCT(layout_run);
	if (line->layout_run_range.start == line->layout_run_range.end) {
		line->layout_run_range.start = layout->layout_runs_count - 1;
		line->layout_run_range.end = layout->layout_runs_count;
	} else {
		line->layout_run_range.end = layout->layout_runs_count;
	}
	assert(line->layout_run_range.end == layout->layout_runs_count);

	// Add the marker layout run front or back depending on the layout direction.
	skb_layout_run_t* marker_run = NULL;
	if (layout_is_rtl) {
		// Add back
		marker_run = &layout->layout_runs[line->layout_run_range.end - 1];
	} else {
		// Add front
		for (int32_t i = line->layout_run_range.end - 1; i > line->layout_run_range.start; i--)
			layout->layout_runs[i] = layout->layout_runs[i-1];
		marker_run = &layout->layout_runs[line->layout_run_range.start];
	}
	SKB_ZERO_STRUCT(marker_run);

	marker_run->type = SKB_CONTENT_RUN_UTF32;
	marker_run->flags |= SKB_LAYOUT_RUN_IS_LIST_MARKER;
	marker_run->direction = layout->resolved_direction;
	marker_run->script = script;
	marker_run->bidi_level = 0;
	marker_run->font_size = font_size;
	marker_run->ref_baseline = ref_baseline;
	marker_run->font_handle = font_handle;
	marker_run->content_run_idx = SKB_INVALID_INDEX; // Mark as invalid so that the run can be skipped e.g. by caret iterator.
	marker_run->content_id = 0;
	marker_run->attributes_range = (skb_range_t){0}; // This will return return empty attribute set, with layout params as parent.
	marker_run->glyph_range.start = layout->glyphs_count;
	marker_run->glyph_range.end = layout->glyphs_count + marker_glyph_count;
	marker_run->cluster_range.start = layout->clusters_count;
	marker_run->cluster_range.end = layout->clusters_count + 1;

	SKB_ARRAY_RESERVE(layout->clusters, layout->clusters_count + 1);
	skb_cluster_t* marker_cluster = &layout->clusters[layout->clusters_count++];
	SKB_ZERO_STRUCT(marker_cluster);
	marker_cluster->text_offset = 0;
	marker_cluster->text_count = 0;
	marker_cluster->glyphs_offset = layout->glyphs_count;
	marker_cluster->glyphs_count = (uint8_t)marker_glyph_count;

	SKB_ARRAY_RESERVE(layout->glyphs, layout->glyphs_count + marker_glyph_count);

	if (layout_is_rtl) {
		marker_run->padding.left = list_marker->spacing;
		marker_run->padding.right = list_marker->indent - total_x_advance - list_marker->spacing;
	} else {
		marker_run->padding.left = list_marker->indent - total_x_advance - list_marker->spacing;
		marker_run->padding.right = list_marker->spacing;
	}

	line->bounds.width += marker_run->padding.left + marker_run->padding.right;

	for (int32_t gi = 0; gi < marker_glyph_count; gi++) {
		skb_glyph_t* glyph = &layout->glyphs[layout->glyphs_count++];
		SKB_ZERO_STRUCT(glyph);
		glyph->offset_x = marker_glyph_offset[gi].x;
		glyph->offset_y = marker_glyph_offset[gi].y + baseline;
		glyph->advance_x = marker_glyph_advance[gi];
		glyph->gid = (uint16_t)marker_glyph_ids[gi];
		line->bounds.width += marker_glyph_advance[gi];
	}
}

static void skb__compact_layout_runs(skb_layout_t* layout, skb_layout_line_t* line, skb_range_t orig_layout_run_range, int32_t insert_count)
{
	// Assume that the pruning did not change the start of the layout run range.
	assert(line->layout_run_range.start == orig_layout_run_range.start);

	line->layout_run_range.end += insert_count;

	const int32_t change = line->layout_run_range.end - orig_layout_run_range.end;
	const int32_t old_tail_count = layout->layout_runs_count - orig_layout_run_range.end;
	const int32_t old_tail_idx = orig_layout_run_range.end;
	const int32_t new_tail_idx = line->layout_run_range.end;

	SKB_ARRAY_RESERVE(layout->layout_runs, layout->layout_runs_count + change);
	layout->layout_runs_count += change;

	if (old_tail_count > 0)
		memmove(&layout->layout_runs[new_tail_idx], &layout->layout_runs[old_tail_idx], old_tail_count * sizeof(skb_layout_run_t));

	// Update indices
	const int32_t line_idx = (int32_t)(line - layout->lines);
	for (int32_t i = line_idx+1; i < layout->lines_count; i++) {
		layout->lines[i].layout_run_range.start += change;
		layout->lines[i].layout_run_range.end += change;
	}
}

static bool skb__truncate_line(skb_layout_t* layout, int32_t line_idx, bool is_last_line_ellipsis, float line_truncate_width, skb_text_overflow_t text_overflow, float paragraph_padding_left, float inner_layout_width, skb_align_t horizontal_align)
{
	skb_layout_line_t* line = &layout->lines[line_idx];

	const float line_contents_width = skb_maxf(0.f, line->bounds.width - line->padding_left - line->padding_right);

	if (line_contents_width <= line_truncate_width && !is_last_line_ellipsis) {
		return false;
	}

	const bool layout_is_rtl = skb_is_rtl(layout->resolved_direction);

	SKB_SET_FLAG(line->flags, SKB_LAYOUT_LINE_IS_TRUNCATED, true);

	skb_range_t orig_layout_run_range = line->layout_run_range;

	// Prune characters to fit the line (this is common with clip and ellipsis).
	skb__pruned_run_info_t pruned_run_info = skb__prune_line_end(layout, line, line_truncate_width);

	if (text_overflow == SKB_OVERFLOW_ELLIPSIS) {

		// Find a text style for the ellipsis text, if not given by truncation.
		if (!pruned_run_info.font_handle) {
			if (layout_is_rtl) {
				// We're truncating front, search from front.
				for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
					const skb_layout_run_t* layout_run = &layout->layout_runs[ri];
					if (layout_run->type == SKB_CONTENT_RUN_UTF8 || layout_run->type == SKB_CONTENT_RUN_UTF32) {
						pruned_run_info.font_handle = layout_run->font_handle;
						pruned_run_info.font_size = layout_run->font_size;
						pruned_run_info.attributes_range = layout_run->attributes_range;
						break;
					}
				}
			} else {
				// We're truncating back, search from back.
				for (int32_t ri = line->layout_run_range.end - 1; ri >= line->layout_run_range.start; ri--) {
					const skb_layout_run_t* layout_run = &layout->layout_runs[ri];
					if (layout_run->type == SKB_CONTENT_RUN_UTF8 || layout_run->type == SKB_CONTENT_RUN_UTF32) {
						pruned_run_info.font_handle = layout_run->font_handle;
						pruned_run_info.font_size = layout_run->font_size;
						pruned_run_info.attributes_range = layout_run->attributes_range;
						break;
					}
				}
			}
		}

		if (!pruned_run_info.font_handle) {
			// Could not find text run on the line, use the defaults from layout instead.
			const uint8_t font_family = skb_attributes_get_font_family(layout->params.layout_attributes, layout->params.attribute_collection);
			pruned_run_info.font_handle = skb_font_collection_get_default_font(layout->params.font_collection, font_family);
			pruned_run_info.font_size = skb_attributes_get_font_size(layout->params.layout_attributes, layout->params.attribute_collection);
			pruned_run_info.attributes_range = (skb_range_t){0}; // Inherit from layout
		}

		if (pruned_run_info.font_handle) {
			const skb_font_t* font = skb_font_collection_get_font(layout->params.font_collection, pruned_run_info.font_handle);
			assert(font);
			const uint8_t script = SBScriptLATN;
			const skb_baseline_t baseline_align = skb_attributes_get_baseline_align(layout->params.layout_attributes, layout->params.attribute_collection);
			const skb_baseline_set_t baseline_set = skb_font_get_baseline_set(layout->params.font_collection, pruned_run_info.font_handle, layout->resolved_direction, script, pruned_run_info.font_size);

			const float baseline = -baseline_set.baselines[baseline_align];
			const float ref_baseline = baseline_set.alphabetic - baseline_set.baselines[baseline_align];

			// Try to use the actual ellipsis character, but fall back to 3 periods.
			int32_t ellipsis_glyph_count = 1;
			hb_codepoint_t ellipsis_gid = 0;
			if (hb_font_get_glyph(font->hb_font, 0x2026 /*ellipsis*/, 0, &ellipsis_gid))
				ellipsis_glyph_count = 1;
			else if (hb_font_get_glyph(font->hb_font, 0x2e /*period*/, 0, &ellipsis_gid))
				ellipsis_glyph_count = 3;

			const float scale = pruned_run_info.font_size * font->upem_scale;
			const float ellipsis_x_advance = (float)hb_font_get_glyph_h_advance(font->hb_font, ellipsis_gid) * scale;
			const float ellipsis_width = ellipsis_x_advance * (float)ellipsis_glyph_count;
			float offset_x = 0.f;
			float offset_y = 0.f;
			hb_position_t x, y;
			if (hb_font_get_glyph_h_origin (font->hb_font, ellipsis_gid, &x, &y)) {
				offset_x = (float)x * scale;
				offset_y = (float)y * scale;
			}
			offset_y -= baseline;

			// Prune the line further until the ellipsis fits.
			const float max_line_width = line_truncate_width - ellipsis_width;
			skb__prune_line_end(layout, line, max_line_width);

			// Place the ellipsis characters.

			// Compact the removed runs, and add a new one at the end of the range for the ellipsis.
			skb__compact_layout_runs(layout, line, orig_layout_run_range, 1);

			// Add the ellipsis layout run front or back depending on the layout direction.
			skb_layout_run_t* ellipsis_run = NULL;
			if (layout_is_rtl) {
				// Add front
				for (int32_t i = line->layout_run_range.end - 1; i > line->layout_run_range.start; i--)
					layout->layout_runs[i] = layout->layout_runs[i-1];
				ellipsis_run = &layout->layout_runs[line->layout_run_range.start];
			} else {
				// Add back
				ellipsis_run = &layout->layout_runs[line->layout_run_range.end - 1];
			}
			SKB_ZERO_STRUCT(ellipsis_run);

			ellipsis_run->type = SKB_CONTENT_RUN_UTF32;
			ellipsis_run->flags |= SKB_LAYOUT_RUN_IS_ELLIPSIS;
			ellipsis_run->direction = layout->resolved_direction;
			ellipsis_run->script = script;
			ellipsis_run->bidi_level = 0;
			ellipsis_run->font_size = pruned_run_info.font_size;
			ellipsis_run->font_handle = pruned_run_info.font_handle;
			ellipsis_run->content_run_idx = 0;
			ellipsis_run->content_id = 0;
			ellipsis_run->attributes_range = pruned_run_info.attributes_range;
			ellipsis_run->glyph_range.start = layout->glyphs_count;
			ellipsis_run->glyph_range.end = layout->glyphs_count + ellipsis_glyph_count;
			ellipsis_run->cluster_range.start = layout->clusters_count;
			ellipsis_run->cluster_range.end = layout->clusters_count + 1;

			const float run_ascender = font->metrics.ascender * pruned_run_info.font_size - baseline;
			const float run_descender = font->metrics.descender * pruned_run_info.font_size - baseline;
			ellipsis_run->bounds.y = line->baseline + run_ascender;
			ellipsis_run->bounds.height = -run_ascender + run_descender;

			ellipsis_run->ref_baseline = line->baseline + ref_baseline;

			if (layout_is_rtl) {
				line->bounds.x -= ellipsis_width;
				ellipsis_run->bounds.x = line->bounds.x + line->padding_left;
			} else {
				ellipsis_run->bounds.x = line->bounds.x + line->bounds.width - line->padding_right;
			}
			ellipsis_run->bounds.width += ellipsis_width;

			line->bounds.width += ellipsis_width;

			SKB_ARRAY_RESERVE(layout->clusters, layout->clusters_count + 1);
			skb_cluster_t* ellipsis_cluster = &layout->clusters[layout->clusters_count++];
			SKB_ZERO_STRUCT(ellipsis_cluster);
			ellipsis_cluster->text_offset = 0; // TODO: this should account for the missing text, but it may be multiple spans, since we're truncating runs in visual order.
			ellipsis_cluster->text_count = 0;
			ellipsis_cluster->glyphs_offset = layout->glyphs_count;
			ellipsis_cluster->glyphs_count = (uint8_t)ellipsis_glyph_count;

			float cur_x = ellipsis_run->bounds.x;
			SKB_ARRAY_RESERVE(layout->glyphs, layout->glyphs_count + ellipsis_glyph_count);
			for (int32_t ei = 0; ei < ellipsis_glyph_count; ei++) {
				skb_glyph_t* glyph = &layout->glyphs[layout->glyphs_count++];
				SKB_ZERO_STRUCT(glyph);

				glyph->offset_x = cur_x + offset_x;
				glyph->offset_y = line->baseline + offset_y;

				glyph->advance_x = ellipsis_x_advance;
				glyph->gid = (uint16_t)ellipsis_gid;

				cur_x += ellipsis_x_advance;
			}
		} else {
			skb__compact_layout_runs(layout, line, orig_layout_run_range, 0);
		}
	} else {
		skb__compact_layout_runs(layout, line, orig_layout_run_range, 0);
	}

	// Realign the line
	const float old_x = line->bounds.x;
	const float line_content_width = skb_maxf(0.f, line->bounds.width - line->padding_left - line->padding_right);
	line->bounds.x = paragraph_padding_left - line->padding_left + skb_calc_align_offset(skb_get_directional_align(layout_is_rtl, horizontal_align), line_content_width, inner_layout_width);

	// Move content
	const float delta_x = line->bounds.x - old_x;
	for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
		skb_layout_run_t* layout_run = &layout->layout_runs[ri];
		layout_run->bounds.x += delta_x;
		for (int32_t gi = layout_run->glyph_range.start; gi < layout_run->glyph_range.end; gi++) {
			skb_glyph_t* glyph = &layout->glyphs[gi];
			glyph->offset_x += delta_x;
		}
	}

	return true;
}

typedef struct skb__calculated_layout_size_t {
	float width;
	float height;
	float first_line_cap_height;
} skb__calculated_layout_size_t;

static bool skb__finalize_line(skb_layout_t* layout, skb_layout_line_t* line, bool is_last_line, const skb_attribute_list_marker_t* list_marker, const float line_break_width, skb__calculated_layout_size_t* layout_size)
{
	// Do not finalize line if it's empty.
	if (!is_last_line && line->layout_run_range.start == line->layout_run_range.end)
		return false;

	const bool layout_is_rtl = skb_is_rtl(layout->resolved_direction);
	const skb_baseline_t baseline_align = skb_attributes_get_baseline_align(layout->params.layout_attributes, layout->params.attribute_collection);

	const int32_t line_idx = (int32_t)(line - layout->lines);

	// The line is still in logical order and not truncated for overflow, grab the text range.
	if (line->layout_run_range.start != line->layout_run_range.end) {
		const skb_layout_run_t* first_layout_run = &layout->layout_runs[line->layout_run_range.start];
		const skb_layout_run_t* last_layout_run = &layout->layout_runs[line->layout_run_range.end - 1];
		const skb_cluster_t first_cluster = skb__layout_cluster_at(layout, first_layout_run->cluster_range.start);
		const skb_cluster_t last_cluster = skb__layout_cluster_at(layout, last_layout_run->cluster_range.end - 1);
		line->text_range.start = first_cluster.text_offset;
		line->text_range.end = last_cluster.text_offset + last_cluster.text_count;
		// Find beginning of the last grapheme on the line (needed or caret positioning, etc).
		line->last_grapheme_offset = skb_layout_align_grapheme_offset(layout, line->text_range.end - 1);
	} else {
		// The last line can be empty, if the last character is new line separator.
		assert(is_last_line);
		line->text_range.start = layout->text_count;
		line->text_range.end = layout->text_count;
		// This is intentionally past the last valid glyph so that we can uniquely address the line using text position.
		line->last_grapheme_offset = layout->text_count;
		// This is intentionally past the last valid glyph so that we can uniquely address the line using text position.
		line->last_grapheme_offset = layout->text_count;
	}

	// Sort in visual order
	skb__reorder_runs(layout, line->layout_run_range);

	// Add list marker on first line if it exists.
	if (line_idx == 0 && list_marker)
		skb__line_append_list_marker_run(layout, line, list_marker);

	//
	// Calculate line height and baseline
	//
	const float max_height = layout->params.layout_height;
	float line_height = 0.f;

	if (line->layout_run_range.start != line->layout_run_range.end) {

		for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
			skb_layout_run_t* layout_run = &layout->layout_runs[ri];
			const skb_attribute_set_t layout_run_attributes = skb__get_run_attributes(layout, layout_run->attributes_range);
			float baseline_align_offset = 0.f;
			if (layout_run->type == SKB_CONTENT_RUN_OBJECT || layout_run->type == SKB_CONTENT_RUN_ICON) {

				const skb_attribute_object_align_t attr_object_align = skb_attributes_get_object_align(layout_run_attributes, layout->params.attribute_collection);
				const skb_attribute_inline_padding_t inline_padding = skb_attributes_get_inline_padding(layout_run_attributes, layout->params.attribute_collection);

				// Find index of the reference glyph to align to.
				int32_t ref_layout_run_idx = ri; // self
				if (attr_object_align.align_ref == SKB_OBJECT_ALIGN_TEXT_BEFORE || attr_object_align.align_ref == SKB_OBJECT_ALIGN_TEXT_BEFORE_OR_AFTER) {
					ref_layout_run_idx = skb__get_text_run_before(layout, ri);
					// If not found, try the other side of allowed.
					if (ref_layout_run_idx == SKB_INVALID_INDEX && attr_object_align.align_ref == SKB_OBJECT_ALIGN_TEXT_BEFORE_OR_AFTER)
						ref_layout_run_idx = skb__get_text_run_after(layout, ri);
				} else if (attr_object_align.align_ref == SKB_OBJECT_ALIGN_TEXT_AFTER || attr_object_align.align_ref == SKB_OBJECT_ALIGN_TEXT_AFTER_OR_BEFORE) {
					ref_layout_run_idx = skb__get_text_run_after(layout, ri);
					// If not found, try the other side of allowed.
					if (ref_layout_run_idx == SKB_INVALID_INDEX && attr_object_align.align_ref == SKB_OBJECT_ALIGN_TEXT_AFTER_OR_BEFORE)
						ref_layout_run_idx = skb__get_text_run_before(layout, ri);
				}

				// Find baseline to align to.
				float ref_baseline = 0.f;
				if (ref_layout_run_idx != SKB_INVALID_INDEX) {
					const skb_layout_run_t* ref_layout_run = &layout->layout_runs[ref_layout_run_idx];
					const skb_baseline_set_t baseline_set = skb_font_get_baseline_set(
						layout->params.font_collection, ref_layout_run->font_handle,
						ref_layout_run->direction, ref_layout_run->script, ref_layout_run->font_size);
					ref_baseline = baseline_set.baselines[attr_object_align.align_baseline] - baseline_set.baselines[baseline_align];
				}

				skb__content_run_t* content_run = &layout->content_runs[layout_run->content_run_idx];
				const float object_height = content_run->content_height + inline_padding.top + inline_padding.bottom;
				const float object_baseline = content_run->content_height * attr_object_align.baseline_ratio + inline_padding.top;

				line_height = skb_maxf(line_height, object_height);

				const float object_ascender = ref_baseline - object_baseline;
				const float object_descender = ref_baseline + object_height - object_baseline;

				line->ascender = skb_minf(line->ascender, object_ascender);
				line->descender = skb_maxf(line->descender, object_descender);

				// Calculate layout run bounds
				layout_run->bounds.y = object_ascender;
				layout_run->bounds.height = object_height;

				layout_run->padding.top = inline_padding.top;
				layout_run->padding.bottom = inline_padding.bottom;

				layout_run->ref_baseline = layout_run->bounds.y + content_run->content_height;

				baseline_align_offset = ref_baseline - object_baseline;

			} else {

				const skb_font_t* font = skb_font_collection_get_font(layout->params.font_collection, layout_run->font_handle);
				assert(font);

				const float font_size = layout_run->font_size;

				float baseline_offset = 0.f;
				if (layout_run->flags & SKB_LAYOUT_RUN_HAS_BASELINE_SHIFT) {
					const float unscaled_font_size = skb_attributes_get_font_size(layout_run_attributes, layout->params.attribute_collection);
					skb_attribute_baseline_shift_t baseline_shift = skb_attributes_get_baseline_shift(layout_run_attributes, layout->params.attribute_collection);
					if (baseline_shift.type == SKB_BASELINE_SHIFT_ABSOLUTE)
						baseline_offset = baseline_shift.offset;
					else if (baseline_shift.type == SKB_BASELINE_SHIFT_FONT_SIZE_RELATIVE)
						baseline_offset = unscaled_font_size * baseline_shift.offset;
					else if (baseline_shift.type == SKB_BASELINE_SHIFT_SUBSCRIPT)
						baseline_offset = unscaled_font_size * font->metrics.subscript_offset;
					else if (baseline_shift.type == SKB_BASELINE_SHIFT_SUPERSCRIPT)
						baseline_offset = unscaled_font_size * font->metrics.superscript_offset;
				}

				const skb_attribute_line_height_t attr_line_height = skb_attributes_get_line_height(layout_run_attributes, layout->params.attribute_collection);
				const float baseline = skb_font_get_baseline(layout->params.font_collection, layout_run->font_handle, baseline_align, layout_run->direction, layout_run->script, font_size);
				const skb_attribute_inline_padding_t inline_padding = skb_attributes_get_inline_padding(layout_run_attributes, layout->params.attribute_collection);

				line_height = skb_maxf(line_height, skb_calculate_line_height(attr_line_height, font, font_size));

				const float run_ascender = font->metrics.ascender * font_size - baseline + baseline_offset - inline_padding.top;
				const float run_descender = font->metrics.descender * font_size - baseline  + baseline_offset+ inline_padding.bottom;

				line->ascender = skb_minf(line->ascender, run_ascender);
				line->descender = skb_maxf(line->descender, run_descender);

				if (line_idx == 0)
					layout_size->first_line_cap_height = skb_minf(layout_size->first_line_cap_height, font->metrics.cap_height * font_size - baseline);

				layout_run->bounds.y = run_ascender;
				layout_run->bounds.height = -run_ascender + run_descender;

				layout_run->padding.top = inline_padding.top;
				layout_run->padding.bottom = inline_padding.bottom;

				// Calculate reference baseline for the run. At this stage Y=0 is at baseline specified by params.baseline_align, calculate the reference baseline relative to that.
				// The OpenType file format is not specific about in which coordinate system the baseline metrics are reported.
				// We assume that they are relative to the alphabetic baseline, as that seems to be the recommendation to author fonts.
				const skb_baseline_set_t baseline_set = skb_font_get_baseline_set(layout->params.font_collection, layout_run->font_handle, layout_run->direction, layout_run->script, layout_run->font_size);
				layout_run->ref_baseline = baseline_set.alphabetic - baseline_set.baselines[baseline_align];

				baseline_align_offset = -baseline;
			}

			for (int32_t gi = layout_run->glyph_range.start; !layout->shape_pieces_count && gi < layout_run->glyph_range.end; gi++) {
				skb_glyph_t* glyph = &layout->glyphs[gi];
				glyph->offset_y += baseline_align_offset;
			}
		}

	} else {
		// If we end up here, we're dealing with last empty new line.
		skb_attribute_set_t attributes = {0};
		float font_size = 0.f;
		if (layout->content_runs_count > 0) {
			const skb__content_run_t* last_content_run = &layout->content_runs[layout->content_runs_count - 1];
			attributes = skb__get_run_attributes(layout, last_content_run->attributes_range);
		} else {
			attributes = layout->params.layout_attributes;
		}
		font_size = skb_attributes_get_font_size(attributes, layout->params.attribute_collection);

		const uint8_t font_family = skb_attributes_get_font_family(attributes, layout->params.attribute_collection);
		const skb_attribute_line_height_t attr_line_height = skb_attributes_get_line_height(attributes, layout->params.attribute_collection);

		const skb_font_handle_t default_font_handle = skb_font_collection_get_default_font(layout->params.font_collection, font_family);
		const skb_font_t* font = skb_font_collection_get_font(layout->params.font_collection, default_font_handle);
		if (font) {
			line_height = skb_maxf(line_height, skb_calculate_line_height(attr_line_height, font, font_size));
			line->ascender = skb_minf(line->ascender, font->metrics.ascender * font_size);
			line->descender = skb_maxf(line->descender, font->metrics.descender * font_size);
			if (line_idx == 0)
				layout_size->first_line_cap_height = font->metrics.cap_height * font_size;
		}
	}

	// Trim white space from end of the line.
	const float whitespace_width = skb__calc_run_end_whitespace(layout, line->layout_run_range);
	if (layout_is_rtl) {
		if (!skb_range_is_empty(line->layout_run_range))
			layout->layout_runs[line->layout_run_range.start].bounds.width -= whitespace_width;
		line->padding_left += whitespace_width;
	} else {
		if (!skb_range_is_empty(line->layout_run_range))
			layout->layout_runs[line->layout_run_range.end - 1].bounds.width -= whitespace_width;
		line->padding_right += whitespace_width;
	}

	if ((layout->params.flags & SKB_LAYOUT_PARAMS_IGNORE_OVERFLOW) == 0) {
		const skb_text_overflow_t text_overflow = skb_attributes_get_text_overflow(layout->params.layout_attributes, layout->params.attribute_collection);
		if (text_overflow != SKB_OVERFLOW_NONE && text_overflow != SKB_OVERFLOW_SCROLL) {
			if ((layout_size->height + line_height) > max_height) {
				// The line will overflow the max height for the layout, trim this and any following lines.

				// Remove the current line.
				if (layout->lines_count > 0) {
					assert(layout->layout_runs_count == line->layout_run_range.end);
					layout->layout_runs_count = line->layout_run_range.start;
					layout->lines_count--;
				}

				// Report max height reached, we'll add ellipsis later.
				layout->flags |= SKB_LAYOUT_IS_TRUNCATED;

				return true;
			}
		}
	}

	line->bounds.height = line_height;
	layout_size->height += line_height;

	const float list_marker_indent = list_marker ? list_marker->indent : 0.f;

	float line_content_width = line->bounds.width;
	if (line_idx == 0) {
		// Negative first line indent to should not affect the line width.
		const skb_attribute_indent_increment_t indent_increment = skb_attributes_get_indent_increment(layout->params.layout_attributes, layout->params.attribute_collection);
		const float negative_indent = skb_minf(0.f, indent_increment.first_line_increment - list_marker_indent);

		if (layout_is_rtl)
			line->padding_right += -negative_indent;
		else
			line->padding_left += -negative_indent;

		line_content_width = skb_maxf(0.f, line_content_width - line->padding_left - line->padding_right);
	}

	layout_size->width = skb_maxf(layout_size->width, line_content_width);

	return false;
}

// Reuse checked row metrics without repeating font work for unchanged rows.
static void skb__append_reflow_row(skb_layout_t* layout, const skb_layout_t* old,
	int32_t source_row, int32_t delta, skb__calculated_layout_size_t* size)
{
	const int32_t row = layout->lines_count, run_index = layout->layout_runs_count;
	SKB_ARRAY_RESERVE(layout->lines, row + 1);
	SKB_ARRAY_RESERVE(layout->layout_runs, run_index + 1);
	skb_layout_line_t* line = &layout->lines[layout->lines_count++];
	skb_layout_run_t* run = &layout->layout_runs[layout->layout_runs_count++];
	*line = skb_layout_get_line_at(old, source_row);
	*run = skb_layout_get_layout_run_at(old, source_row);
	line->text_range.start += delta; line->text_range.end += delta;
	line->last_grapheme_offset += delta;
	line->layout_run_range = (skb_range_t){run_index, run_index + 1};
	line->padding_left = line->padding_right = 0.f;
	run->glyph_range.start += delta; run->glyph_range.end += delta;
	run->cluster_range.start += delta; run->cluster_range.end += delta;
	// The incremental guard requires alphabetic, unshifted, unpadded font metrics.
	run->bounds.y = line->ascender;
	run->ref_baseline = 0.f;
	size->height += line->bounds.height;
	size->width = skb_maxf(size->width, line->bounds.width);
	if (!row) {
		const skb_font_t* font = skb_font_collection_get_font(layout->params.font_collection, run->font_handle);
		size->first_line_cap_height = font->metrics.cap_height * run->font_size;
	}
}

static bool skb__equals_inline_padding(const skb_attribute_inline_padding_t* a, const skb_attribute_inline_padding_t* b)
{
	return skb_equalsf(a->start, b->start, 1e-6f)
		&& skb_equalsf(a->end, b->end, 1e-6f)
		&& skb_equalsf(a->top, b->top, 1e-6f)
		&& skb_equalsf(a->bottom, b->bottom, 1e-6f);
}

static void skb__update_line_culling_bounds(skb_layout_t* layout, skb_layout_line_t* line)
{
	if (line->layout_run_range.start != line->layout_run_range.end) {
		line->culling_bounds = skb_rect2_make_undefined();
		line->common_glyph_bounds = skb_rect2_make_undefined();
		for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
			const skb_layout_run_t layout_run_value = skb_layout_get_layout_run_at(layout, ri);
			const skb_layout_run_t* layout_run = &layout_run_value;
			if (layout_run->type == SKB_CONTENT_RUN_OBJECT || layout_run->type == SKB_CONTENT_RUN_ICON) {
				// Object or Icon
				line->culling_bounds = skb_rect2_union(line->culling_bounds, layout_run->bounds);
			} else {
				// Text
				if (layout_run->glyph_range.start != layout_run->glyph_range.end) {
					float indexed_x = line->bounds.x;
					for (int32_t gi = layout_run->glyph_range.start; gi < layout_run->glyph_range.end; gi++) {
						skb_glyph_t glyph_value = skb__layout_shape_glyph_at(layout, gi);
						if (layout->shape_pieces_count) {
							glyph_value.offset_x = indexed_x;
							glyph_value.offset_y = line->baseline;
							indexed_x += glyph_value.advance_x;
						}
						const skb_glyph_t* glyph = &glyph_value;
						const skb_rect2_t glyph_bounds = skb_font_get_glyph_bounds(layout->params.font_collection, layout_run->font_handle, glyph->gid, layout_run->font_size);
						// Calculate glyph bounds that can encompass all the glyphs in the line, used for per glyph culling.
						line->common_glyph_bounds = skb_rect2_union(line->common_glyph_bounds, glyph_bounds);
						// Calculate line bounds, using glyph bounds offset to glyph position.
						line->culling_bounds = skb_rect2_union(line->culling_bounds, skb_rect2_translate(glyph_bounds, (skb_vec2_t){ glyph->offset_x, glyph->offset_y }));
					}
				}
			}
		}
	}

}

static void skb__clear_decorations_for_line(skb_layout_t* layout, int32_t line_idx)
{
	skb_layout_line_t* line = &layout->lines[line_idx];

	if (skb_range_is_empty(line->decorations_range))
		return;

	const int32_t old_tail_idx = line->decorations_range.end;
	const int32_t new_tail_idx = line->decorations_range.start;
	const int32_t tail_count = layout->decorations_count - old_tail_idx;
	const int32_t remove_count = line->decorations_range.end - line->decorations_range.start;

	memmove(layout->decorations + new_tail_idx, layout->decorations + old_tail_idx, tail_count * sizeof(skb_decoration_t));
	layout->decorations_count -= remove_count;

	for (int32_t i = line_idx + 1; i < layout->lines_count; i++) {
		layout->lines[i].decorations_range.start -= remove_count;
		layout->lines[i].decorations_range.end -= remove_count;
	}

	// Make range empty
	line->decorations_range.end = line->decorations_range.start;
}


typedef struct skb__active_decoration_t {
	skb_range_t layout_run_range;
	skb_attribute_t attribute;
	float font_size;
} skb__active_decoration_t;

static bool skb__paints_equal(const skb_attribute_paint_t* a, const skb_attribute_paint_t* b)
{
	return a && b && memcmp(a, b, sizeof(skb_attribute_paint_t)) == 0;
}

static void skb__emit_decoration(skb_layout_t* layout, const skb_layout_line_t* line, const skb__active_decoration_t* active)
{
	const float font_size = layout->layout_runs[active->layout_run_range.start].font_size;
	const skb_attribute_decoration_t attr_decoration = active->attribute.decoration;

	// Find line position.
	float line_position = 0.f; // At baseline
	float line_position_div = 0.0f;
	float thickness = 0.f;
	float thickness_div = 0.f;

	// Calculate the position of the line.
	// The OpenType file format is not specific about in which coordinate system the baseline metrics are reported.
	// We assume that they are relative to the alphabetic baseline, as that seems to be the recommendation to author fonts.
	const float base_ref_baseline = layout->layout_runs[active->layout_run_range.start].ref_baseline;
	skb_font_handle_t prev_font_handle = 0;
	for (int32_t sri = active->layout_run_range.start; sri < active->layout_run_range.end; sri++) {
		const skb_layout_run_t* run = &layout->layout_runs[sri];

		if (run->font_handle != prev_font_handle) {
			const skb_font_t* font = skb_font_collection_get_font(layout->params.font_collection, run->font_handle);
			if (font) {
				const float delta_y = run->ref_baseline - base_ref_baseline;
				if (attr_decoration.position == SKB_DECORATION_LINE_UNDER) {
					line_position = skb_maxf(line_position, delta_y + font->metrics.underline_offset * font_size);
					thickness += font->metrics.underline_size * font_size;
				} else if (attr_decoration.position == SKB_DECORATION_LINE_BOTTOM) {
					line_position = skb_maxf(line_position, delta_y + font->metrics.descender * font_size);
					thickness += font->metrics.underline_size * font_size;
				} else if (attr_decoration.position == SKB_DECORATION_LINE_OVER) {
					line_position = skb_minf(line_position, delta_y + font->metrics.ascender * font_size);
					thickness += font->metrics.underline_size * font_size;
				} else if (attr_decoration.position == SKB_DECORATION_LINE_THROUGH) {
					line_position += delta_y + font->metrics.strikeout_offset * font_size;
					line_position_div += 1.0f;
					thickness += font->metrics.strikeout_size * font_size;
				}
				thickness_div += 1.f;
			}
			prev_font_handle = run->font_handle;
		}
	}

	// Average position if requested.
	if (line_position_div > 0.f)
		line_position /= line_position_div;

	// Use thickness from the attribute if specified, or calculate average of thickness based on font data.
	if (attr_decoration.thickness > 0.f) {
		thickness = attr_decoration.thickness;
	} else {
		if (thickness_div > 0.f)
			thickness /= thickness_div;
	}

	// Apply offset.
	if (attr_decoration.position == SKB_DECORATION_LINE_UNDER || attr_decoration.position == SKB_DECORATION_LINE_BOTTOM)
		line_position += attr_decoration.offset;
	else if (attr_decoration.position == SKB_DECORATION_LINE_THROUGH || attr_decoration.position == SKB_DECORATION_LINE_OVER)
		line_position -= attr_decoration.offset;

	// Calculate position of the range.
	float start_x = 0.f, end_x = 0.f;
	skb__calc_run_range_end_points(layout, line, active->layout_run_range, &start_x, &end_x);

	// Add decoration
	SKB_ARRAY_RESERVE(layout->decorations, layout->decorations_count + 1);
	skb_decoration_t* decoration = &layout->decorations[layout->decorations_count++];
	decoration->type = SKB_DECORATION_LINE;
	decoration->layer = attr_decoration.position == SKB_DECORATION_LINE_OVER ? SKB_DECORATION_OVER : SKB_DECORATION_UNDER;
	decoration->line.x = start_x;
	decoration->line.y = base_ref_baseline + line_position;
	decoration->line.length = end_x - start_x;
	decoration->line.pattern_offset = start_x;
	decoration->line.thickness = thickness;
	decoration->line.style = attr_decoration.style;
	decoration->line.position = attr_decoration.position;
	decoration->line.paint_tag = attr_decoration.paint_tag;
	decoration->line.layout_run_idx = (uint16_t)active->layout_run_range.start;
}

enum {
	SKB__MAX_ACTIVE_DECORATIONS = 8,
	SKB__MAX_ACTIVE_BG_PAINTS = 8,
};
static void skb__build_decorations_for_line(skb_layout_t* layout, int32_t line_idx)
{
	skb_layout_line_t* line = &layout->lines[line_idx];

	line->decorations_range.start = layout->decorations_count;

	// Text background.
	{
		skb_decoration_t* active_background = NULL;

		const skb_attribute_paint_t* active_paints[SKB__MAX_ACTIVE_BG_PAINTS];
		int32_t active_paints_count = 0;

		for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
			const skb_layout_run_t* cur_run = &layout->layout_runs[ri];

			const skb_attribute_set_t run_attributes = skb__get_run_attributes(layout, cur_run->attributes_range);
			const skb_attribute_paint_t* run_paints[SKB__MAX_ACTIVE_BG_PAINTS];
			const int32_t run_paints_count = skb_attributes_get_paints_by_tag(SKB_PAINT_TEXT_BACKGROUND, run_attributes, layout->params.attribute_collection, run_paints, SKB_COUNTOF(run_paints));

			int32_t match_count = 0;
			if (run_paints_count == active_paints_count) {
				for (int32_t i = 0; i < active_paints_count; i++) {
					if (!skb__paints_equal(active_paints[i], run_paints[i]))
						match_count++;
				}
			}

			if (active_background) {
				if (match_count == active_paints_count) {
					// Update
					active_background->rect.y = skb_minf(active_background->rect.y, cur_run->bounds.y);
					active_background->rect.height = skb_maxf(active_background->rect.height, cur_run->bounds.height);
					active_background->rect.width = (cur_run->bounds.x - active_background->rect.x) + cur_run->bounds.width;
				} else {
					// Close
					active_background = NULL;
					active_paints_count = 0;
				}
			}
			if (!active_background) {
				if (run_paints_count) {
					// Start new
					SKB_ARRAY_RESERVE(layout->decorations, layout->decorations_count + 1);
					active_background = &layout->decorations[layout->decorations_count++];
					active_background->type = SKB_DECORATION_RECT;
					active_background->layer = SKB_DECORATION_UNDER;
					active_background->rect.x = cur_run->bounds.x;
					active_background->rect.y = cur_run->bounds.y;
					active_background->rect.height = cur_run->bounds.height;
					active_background->rect.width = cur_run->bounds.width;
					active_background->rect.paint_tag = SKB_PAINT_TEXT_BACKGROUND;
					active_background->rect.layout_run_idx = (uint16_t)ri;
					active_background = 0;

					for (int32_t i = 0; i < run_paints_count; i++)
						active_paints[i] = run_paints[i];
					active_paints_count = run_paints_count;
				}
			}
		}
	}


	// Decoration lines
	{
		skb__active_decoration_t active_decorations[SKB__MAX_ACTIVE_DECORATIONS];
		int32_t active_decorations_count = 0;

		for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
			const skb_layout_run_t* cur_run = &layout->layout_runs[ri];
			if (cur_run->type == SKB_CONTENT_RUN_UTF8 || cur_run->type == SKB_CONTENT_RUN_UTF32) {

				const skb_attribute_set_t layout_run_attributes = skb__get_run_attributes(layout, cur_run->attributes_range);
				const skb_attribute_t* decorations[SKB__MAX_ACTIVE_DECORATIONS];
				int32_t decorations_count = skb_attributes_get_by_kind(SKB_ATTRIBUTE_DECORATION, layout_run_attributes, layout->params.attribute_collection, decorations, SKB_COUNTOF(decorations));
				// We need use the unscale font size for decorations, so that super/subscript text is treated as normal.
				const float font_size = (decorations_count > 0) ? skb_attributes_get_font_size(layout_run_attributes, layout->params.attribute_collection) : 0.f;

				// Keep track of the run range of decorations that share the same style.
				for (int32_t ai = 0; ai < active_decorations_count; ai++) {
					int32_t match_idx = SKB_INVALID_INDEX;
					for (int32_t di = 0; di < decorations_count; di++) {
						if (memcmp(&active_decorations[ai].attribute, decorations[di], sizeof(skb_attribute_t)) == 0) {
							// Throughlines also expect matching font size.
							if (active_decorations[ai].attribute.decoration.position == SKB_DECORATION_LINE_THROUGH
								&& !skb_equalsf(active_decorations[ai].font_size, font_size, 1e-6f))
								continue;
							match_idx = di;
							break;
						}
					}
					if (match_idx != SKB_INVALID_INDEX) {
						// We found matching decoration, update range.
						active_decorations[ai].layout_run_range.end = ri + 1;
						// Consume the decoration so that it will not used again.
						decorations[match_idx] = decorations[decorations_count-1];
						decorations_count--;
					} else {
						// This run does not have the active decoration anymore, close.
						skb__emit_decoration(layout, line, &active_decorations[ai]);
						// Remove
						active_decorations[ai] = active_decorations[active_decorations_count-1];
						active_decorations_count--;
						ai--;
					}
				}

				// Add any remaining decorations as new.
				for (int32_t di = 0; di < decorations_count; di++) {
					if (active_decorations_count < SKB__MAX_ACTIVE_DECORATIONS) {
						skb__active_decoration_t* active = &active_decorations[active_decorations_count++];
						active->layout_run_range.start = ri;
						active->layout_run_range.end = ri+1;
						active->attribute = *decorations[di];
						active->font_size = font_size;
					}
				}
			} else {
				// Flush
				for (int32_t ai = 0; ai < active_decorations_count; ai++)
					skb__emit_decoration(layout, line, &active_decorations[ai]);
				active_decorations_count = 0;
			}
		}
		// Flush
		for (int32_t i = 0; i < active_decorations_count; i++)
			skb__emit_decoration(layout, line, &active_decorations[i]);
	}

	line->decorations_range.end = layout->decorations_count;
}

void skb__layout_lines(skb__layout_build_context_t* build_context, skb_layout_t* layout)
{
	layout->reflow_measured_clusters = 0;
	layout->reflowed_rows = layout->reused_prefix_rows = layout->reused_suffix_rows = 0;
	const bool ignore_must_breaks = layout->params.flags & SKB_LAYOUT_PARAMS_IGNORE_MUST_LINE_BREAKS;
	const bool has_width_constraint = layout->params.layout_width >= 0.f;
	const bool has_height_constraint = layout->params.layout_height >= 0.f;

	layout->bounds = (skb_rect2_t){0};
	layout->padding = (skb_padding2_t){0};
	layout->advance_y = 0.f;
	layout->flags = 0;

	layout->layout_runs_count = 0;

	skb__calculated_layout_size_t calculated_size = {0};

	skb_layout_line_t* cur_line = skb__add_line(layout);

	const bool layout_is_rtl = skb_is_rtl(layout->resolved_direction);
	const skb_text_wrap_t text_wrap = has_width_constraint ? skb_attributes_get_text_wrap(layout->params.layout_attributes, layout->params.attribute_collection) : SKB_WRAP_NONE;

	// Handle horizontal padding and indent
	const skb_attribute_paragraph_padding_t paragraph_padding = skb_attributes_get_paragraph_padding(layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_attribute_indent_increment_t indent_increment = skb_attributes_get_indent_increment(layout->params.layout_attributes, layout->params.attribute_collection);
	const int32_t indent_level = skb_attributes_get_indent_level(layout->params.layout_attributes, layout->params.attribute_collection);

	// In case of multiple list markers, pick one based on indent level.
	const skb_attribute_t* list_markers[16];
	const int32_t list_markers_count = skb_attributes_get_by_kind(SKB_ATTRIBUTE_LIST_MARKER, layout->params.layout_attributes, layout->params.attribute_collection, list_markers, SKB_COUNTOF(list_markers));
	const skb_attribute_list_marker_t* list_marker = list_markers_count > 0 ? &list_markers[indent_level % list_markers_count]->list_marker : NULL;
	if (list_marker && list_marker->style == SKB_LIST_MARKER_NONE)
		list_marker = NULL;
	const float list_marker_indent = list_marker ? list_marker->indent : 0.f;

	SKB_ARRAY_RESERVE(layout->layout_runs, layout->shaping_runs_count);

	// Wrapping
	bool max_heigh_reached = false;
 	skb_layout_run_t* cur_layout_run = NULL;
	skb__shaping_run_cluster_iter_t it = skb__shaping_run_cluster_iter_make(layout);

	const float horizontal_padding_max = has_width_constraint ? layout->params.layout_width : FLT_MAX;
	const float horizontal_padding_start = skb_minf(paragraph_padding.start + (float)indent_level * indent_increment.level_increment + list_marker_indent, horizontal_padding_max);
	const float horizontal_padding_end = skb_minf(paragraph_padding.end, horizontal_padding_max - horizontal_padding_start);

	const float inner_layout_width = has_width_constraint ? skb_maxf(0.f, layout->params.layout_width - (horizontal_padding_start + horizontal_padding_end)) : 0.f;
	const float tab_stop_increment = skb_attributes_get_tab_stop_increment(layout->params.layout_attributes, layout->params.attribute_collection);

	// Init the line break width to the first line width (will be reset to inner_layout_width after first line).
	float line_break_width = skb_maxf(0.f, inner_layout_width - indent_increment.first_line_increment);

	if (build_context->incremental_rows) {
		const skb_layout_t* old = build_context->reusable_culling_layout;
		int32_t lo = 0, hi = old->lines_count;
		while (lo < hi) {
			const int32_t mid = lo + (hi - lo) / 2;
			if (skb_layout_get_line_at(old, mid).text_range.end <= build_context->culling_edit_start) lo = mid + 1;
			else hi = mid;
		}
		// The initial empty row has no content and may be replaced by the prefix.
		layout->lines_count = 0;
		for (int32_t row = 0; row < lo; ++row)
			skb__append_reflow_row(layout, old, row, 0, &calculated_size);
		layout->reused_prefix_rows = lo;
		cur_line = skb__add_line(layout);
		it.cluster_idx = lo < old->lines_count ? skb_layout_get_line_at(old, lo).text_range.start : 0;
		if (lo) line_break_width = inner_layout_width;
	}

	// Retain lookahead for a word split over several lines. Scanning the whole
	// remaining word on every split makes character wrapping quadratic.
	const skb__shape_piece_t* measured_piece = NULL;
	bool has_word_remainder = false;
	skb__shaping_run_cluster_iter_t word_end_it = it;
	double word_remainder_width = 0.0;
	float word_end_whitespace_width = 0.f;
	bool word_must_break = false;

	while (skb__shaping_run_cluster_iter_is_valid(&it, layout) && !max_heigh_reached) {
		if (build_context->incremental_rows && !has_word_remainder &&
			it.cluster_idx >= build_context->culling_edit_end + build_context->edit_delta) {
			const skb_layout_t* old = build_context->reusable_culling_layout;
			const int32_t source = it.cluster_idx - build_context->edit_delta;
			int32_t lo = 0, hi = old->lines_count;
			while (lo < hi) {
				const int32_t mid = lo + (hi - lo) / 2;
				if (skb_layout_get_line_at(old, mid).text_range.start < source) lo = mid + 1;
				else hi = mid;
			}
			const bool empty = skb_range_is_empty(cur_line->layout_run_range);
			const int32_t completed_rows = layout->lines_count - (empty ? 1 : 0);
			const bool begins_row = empty || cur_line->bounds.width +
				skb__layout_shape_glyph_at(layout, it.cluster_idx).advance_x > line_break_width;
			if (lo < old->lines_count && skb_layout_get_line_at(old, lo).text_range.start == source &&
				lo == completed_rows && begins_row) {
				if (empty) --layout->lines_count;
				else skb__finalize_line(layout, cur_line, false, NULL, line_break_width, &calculated_size);
				for (int32_t row = lo; row < old->lines_count; ++row)
					skb__append_reflow_row(layout, old, row, build_context->edit_delta, &calculated_size);
				layout->reused_suffix_rows = old->lines_count - lo;
				cur_line = NULL;
				break;
			}
		}
		// Calc run up to the next line break.
		skb__shaping_run_cluster_iter_t start_it = it;
		skb__shaping_run_cluster_iter_t end_it = it;

		float run_end_whitespace_width = 0.f;
		float run_width = 0.f;

		bool tab_overflows = false;
		bool must_break = false;
		bool contains_tab = false;
		double measured_word_width = 0.0;
		if (has_word_remainder) {
			end_it = word_end_it;
			run_width = (float)word_remainder_width;
			measured_word_width = word_remainder_width;
			run_end_whitespace_width = word_end_whitespace_width;
			must_break = word_must_break;
		}
		while (!has_word_remainder && skb__shaping_run_cluster_iter_is_valid(&end_it, layout)) {

			// Advance whole glyph cluster, cannot split in between.
			++layout->reflow_measured_clusters;
			skb_cluster_t cluster;
			float cluster_width;
			uint8_t text_flags;
			uint32_t codepoint;
			if (layout->shape_pieces_count) {
				// Indexed shape pieces have one glyph per ASCII codepoint. Read
				// the immutable block once and keep the piece across sequential
				// clusters; lookahead may restart before the previous position.
				const int32_t index = end_it.cluster_idx;
				if (!measured_piece || index < measured_piece->destination_start ||
					index >= measured_piece->destination_start + measured_piece->count)
					measured_piece = skb__layout_piece_at(layout, index);
				const int32_t source = measured_piece->source_start + index - measured_piece->destination_start;
				cluster = measured_piece->block->clusters[source];
				cluster.text_offset += measured_piece->destination_start - measured_piece->source_start;
				cluster.glyphs_offset += measured_piece->destination_start - measured_piece->source_start;
				cluster_width = measured_piece->block->glyphs[source].advance_x;
				const skb__shaping_run_t* run = &layout->shaping_runs[end_it.shaping_run_idx];
				if (index == run->cluster_range.start) cluster_width += run->padding_start;
				if (index == run->cluster_range.end - 1) cluster_width += run->padding_end;
				text_flags = measured_piece->block->properties[source].flags;
				codepoint = measured_piece->block->text[source];
			} else {
				cluster = skb__layout_cluster_at(layout, end_it.cluster_idx);
				cluster_width = skb__get_cluster_width(layout, end_it.shaping_run_idx, end_it.cluster_idx);
				const int cp_offset = cluster.text_offset + cluster.text_count - 1;
				text_flags = skb__layout_text_property_at(layout, cp_offset).flags;
				codepoint = skb__layout_text_at(layout, cp_offset);
			}

			// Handle tabs
			bool codepoint_is_tab = false;
			if (codepoint == SKB_CHAR_HORIZONTAL_TAB && tab_stop_increment > 0.f) {
				// Calculate the next tab stop.
				const float cur_pos = cur_line->bounds.width + run_width + run_end_whitespace_width;
				const float next_tab_stop = floorf((cur_pos + tab_stop_increment) / tab_stop_increment) * tab_stop_increment;

				// Check if the tab will overflow the width, if so reset to the first tab on new line and signal to break line.
				float tab_width = 0.f;
				if (next_tab_stop > line_break_width) {
					tab_overflows = true;
					tab_width = tab_stop_increment;
				} else {
					tab_width = next_tab_stop - cur_pos;
				}

				// Update glyph width to match the tab width.
				const int32_t cluster_last_glyph_idx = cluster.glyphs_offset + cluster.glyphs_count - 1;
				assert(!layout->shape_pieces_count);
				layout->glyphs[cluster_last_glyph_idx].advance_x = tab_width;
				cluster_width = tab_width;
				codepoint_is_tab = true;
				contains_tab = true;
			}

			// Keep track of the white space after the run end, it will not be taken into account for the line breaking.
			// When the direction does not match, the space will be inside the line (not end of it), so we ignore that.
			// Treat tab as non-whitespace so that it allocates space at the end of the line too.
			const bool codepoint_is_rtl = skb_is_rtl(layout->shaping_runs[end_it.shaping_run_idx].direction);
			const bool codepoint_is_whitespace = (text_flags & SKB_TEXT_PROP_WHITESPACE);
			const bool codepoint_is_control = (text_flags & SKB_TEXT_PROP_CONTROL);
			if (codepoint_is_rtl == layout_is_rtl && (codepoint_is_whitespace || codepoint_is_control) && !codepoint_is_tab) {
				run_end_whitespace_width += cluster_width;
			} else {
				if (run_end_whitespace_width > 0.f) {
					run_width += run_end_whitespace_width;
					measured_word_width += run_end_whitespace_width;
					run_end_whitespace_width = 0.f;
				}
				run_width += cluster_width;
				measured_word_width += cluster_width;
			}

			// Advance to next cluster.
			skb__shaping_run_cluster_iter_next(&end_it, layout);

			if (text_flags & SKB_TEXT_PROP_MUST_LINE_BREAK) {
				must_break = true;
				break;
			}
			if (text_flags & SKB_TEXT_PROP_ALLOW_LINE_BREAK)
				break;
			// Once a word exceeds one complete row, WORD_CHAR must split it.
			// Further lookahead cannot change that decision; retain the original
			// accumulation order while measuring only through the first overflow.
			if (build_context->incremental_rows && measured_word_width > line_break_width)
				break;
		}

		has_word_remainder = false;
		if (text_wrap == SKB_WRAP_WORD_CHAR && run_width > line_break_width) {
			// If text wrap is set to word & char, allow to break at a character when the whole word does not fit.

			// Start a new line
			max_heigh_reached = skb__finalize_line(layout, cur_line, false, list_marker, line_break_width, &calculated_size);
			cur_line = NULL;
			if (max_heigh_reached)
				break;
			cur_line = skb__add_line(layout);
			cur_layout_run = NULL;
			line_break_width = inner_layout_width;

			// Tabs depend on the current line origin and must be measured again.
			word_end_it = end_it;
			word_remainder_width = measured_word_width;
			word_end_whitespace_width = run_end_whitespace_width;
			word_must_break = must_break;
			// Fit as many glyphs as we can on the line, and adjust run_end up to that point.
			run_width = 0.f;
			skb__shaping_run_cluster_iter_t cit = start_it;
			while (skb__shaping_run_cluster_iter_less(&cit, &end_it)) {
				float cluster_width = skb__get_cluster_width(layout, cit.shaping_run_idx, cit.cluster_idx);
				if ((cur_line->bounds.width + run_width + cluster_width) > line_break_width) {
					// This glyph would overflow, stop here. run_end is exclusive, so one past the last valid index.
					end_it = cit;
					break;
				}
				run_width += cluster_width;
				skb__shaping_run_cluster_iter_next(&cit, layout);
			}
			// Consume at least one cluster so that we don't get stuck.
			if (skb__shaping_run_cluster_iter_equals(&start_it, &end_it)) {
				run_width = skb__get_cluster_width(layout, start_it.shaping_run_idx, start_it.cluster_idx);
				end_it = start_it;
				skb__shaping_run_cluster_iter_next(&end_it, layout);
			}

			word_remainder_width -= run_width;
			// Re-measure the short tail in its original accumulation order, so
			// rounding of the cached total cannot change the final wrap decision.
			has_word_remainder = !contains_tab && word_remainder_width > 2.0 * line_break_width
				&& skb__shaping_run_cluster_iter_less(&end_it, &word_end_it);
			// Update width so far.
			cur_line->bounds.width += run_width;
			cur_layout_run = skb__line_append_shaping_run_range(layout, cur_line, cur_layout_run, start_it, end_it);

		} else {
			// If the word does not fit, or tab brought us to the next line, start a new line (unless it's an empty line).
			const bool width_overflows = (cur_line->bounds.width + run_width) > line_break_width;
			if (text_wrap != SKB_WRAP_NONE && (width_overflows || tab_overflows)) {
				max_heigh_reached = skb__finalize_line(layout, cur_line, false, list_marker, line_break_width, &calculated_size);
				cur_line = NULL;
				if (max_heigh_reached)
					break;
				cur_line = skb__add_line(layout);
				cur_layout_run = NULL;
				line_break_width = inner_layout_width;
			}

			// Update width so far.
			cur_line->bounds.width += run_width + run_end_whitespace_width;
			cur_layout_run = skb__line_append_shaping_run_range(layout, cur_line, cur_layout_run, start_it, end_it);

			if (must_break && !ignore_must_breaks) {
				// Line break character start a new line.
				max_heigh_reached = skb__finalize_line(layout, cur_line, false, list_marker, line_break_width, &calculated_size);
				cur_line = NULL;
				if (max_heigh_reached)
					break;
				cur_line = skb__add_line(layout);
				cur_layout_run = NULL;
				line_break_width = inner_layout_width;
			}
		}

		// We have consumed the clusters up to end_it-1, continue new word from end_t.
		it = end_it;
	}
	// Finalize last line
	if (cur_line)
		max_heigh_reached = skb__finalize_line(layout, cur_line, true, list_marker, line_break_width, &calculated_size);

	layout->reflowed_rows = layout->lines_count - layout->reused_prefix_rows - layout->reused_suffix_rows;

	//
	// Align layout and lines
	//

	const skb_align_t horizontal_align = skb_attributes_get_horizontal_align(layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_align_t vertical_align = skb_attributes_get_vertical_align(layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_vertical_trim_t vertical_trim = skb_attributes_get_vertical_trim(layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_attribute_paragraph_padding_t vertical_padding = skb_attributes_get_paragraph_padding(layout->params.layout_attributes, layout->params.attribute_collection);

	// Use group spacing for vertical padding based on if the previous/next paragraph has same tag.
	const float vertical_padding_top = (layout->params.flags & SKB_LAYOUT_PARAMS_SAME_GROUP_BEFORE) ? vertical_padding.group_spacing * 0.5f : vertical_padding.top;
	const float vertical_padding_bottom = (layout->params.flags & SKB_LAYOUT_PARAMS_SAME_GROUP_AFTER) ? vertical_padding.group_spacing * 0.5f : vertical_padding.bottom;

	if (vertical_trim == SKB_VERTICAL_TRIM_CAP_TO_BASELINE) {
		// Adjust the calculated_height so that first line only accounts for cap height (not all the way to ascender), and last line does not count descender.
		const float first_line_ascender = layout->lines[0].ascender;
		const float height_diff = calculated_size.first_line_cap_height - first_line_ascender; // Note: cap height and ascender are negative.
		calculated_size.height -= height_diff;
		const float last_line_descender = layout->lines[layout->lines_count-1].descender;
		calculated_size.height -= last_line_descender;
	}

	// When text wrapping, the calculated width is always the available width.
	// This does not affect the visual result, but gives better behavior for the editor.
	if (text_wrap != SKB_WRAP_NONE) {
		calculated_size.width = inner_layout_width;
	}

	const float container_width = has_width_constraint ? inner_layout_width : calculated_size.width;

	// Align layout
	const float paragraph_padding_left = layout_is_rtl ? horizontal_padding_end : horizontal_padding_start;
	const float paragraph_padding_right = layout_is_rtl ? horizontal_padding_start : horizontal_padding_end;
	const float paragraph_padding_top = vertical_padding_top;
	const float paragraph_padding_bottom = vertical_padding_bottom;

	skb_rect2_t content_bounds = {0};
	content_bounds.x = skb_calc_align_offset(skb_get_directional_align(layout_is_rtl, horizontal_align), calculated_size.width, container_width);
	content_bounds.x += paragraph_padding_left;

	if ((layout->params.flags & SKB_LAYOUT_PARAMS_IGNORE_VERTICAL_ALIGN) || !has_height_constraint)
		content_bounds.y = 0.f;
	else
		content_bounds.y = skb_calc_align_offset(vertical_align, calculated_size.height, layout->params.layout_height);
	content_bounds.y += paragraph_padding_top;

	content_bounds.width = calculated_size.width;
	content_bounds.height = calculated_size.height;
	layout->advance_y = paragraph_padding_top + calculated_size.height + paragraph_padding_bottom;

	layout->bounds.x = content_bounds.x - paragraph_padding_left;
	layout->bounds.y = content_bounds.y - paragraph_padding_top;

	layout->bounds.width = content_bounds.width + paragraph_padding_left + paragraph_padding_right;
	layout->bounds.height = content_bounds.height + paragraph_padding_top + paragraph_padding_bottom;

	layout->padding.left = paragraph_padding_left;
	layout->padding.right = paragraph_padding_right;
	layout->padding.top = paragraph_padding_top;
	layout->padding.bottom = paragraph_padding_bottom;

	float start_y = content_bounds.y;

	if (vertical_trim == SKB_VERTICAL_TRIM_CAP_TO_BASELINE) {
		// Adjust start position so that the top is aligned to cap height.
		const float first_line_ascender = layout->lines[0].ascender;
		const float height_diff = calculated_size.first_line_cap_height - first_line_ascender; // Note: cap height and ascender are negative.
		start_y -= height_diff;
	}

	// Align lines
	for (int32_t li = 0; li < layout->lines_count; li++) {
		skb_layout_line_t* line = &layout->lines[li];

		// Align line.
		// The line is aligned to content width, which does not include padding (negative indent, trimmed whitespace)
		// The line bounds include padding, so that it can be always used as line start location (i.e. for caret iterator).
		const float line_content_width = skb_maxf(0.f, line->bounds.width - line->padding_left - line->padding_right);
		line->bounds.x = paragraph_padding_left - line->padding_left + skb_calc_align_offset(skb_get_directional_align(layout_is_rtl, horizontal_align), line_content_width, container_width/*inner_layout_width*/);
		line->bounds.y = start_y;

		// Update glyph offsets
		const float leading = line->bounds.height - (-line->ascender + line->descender);
		const float leading_above = leading * 0.5f;
		line->baseline = line->bounds.y + leading_above - line->ascender;

		skb_attribute_inline_padding_t prev_inline_padding = {0};

		float cur_x = line->bounds.x;
		for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
			skb_layout_run_t* layout_run = &layout->layout_runs[ri];
			const skb_attribute_set_t layout_run_attributes = skb__get_run_attributes(layout, layout_run->attributes_range);

			const skb_attribute_inline_padding_t inline_padding = skb_attributes_get_inline_padding(layout_run_attributes, layout->params.attribute_collection);

			layout_run->bounds.x = cur_x;
			layout_run->bounds.width = 0.f;

			layout_run->bounds.y += line->baseline;

			layout_run->ref_baseline += line->baseline;

			// Apply padding when it changes between runs, and the layout run contains the contents start or end..
			if (layout_run->flags & SKB_LAYOUT_RUN_HAS_START) {
				skb_layout_run_t* prev_layout_run = (ri > line->layout_run_range.start) ? &layout->layout_runs[ri - 1] : NULL;

				const bool are_same_run = prev_layout_run
					&& prev_layout_run->content_id == layout_run->content_id
					&& skb__equals_inline_padding(&prev_inline_padding, &inline_padding);

				if (!are_same_run) {
					// Apply padding to previous line if possible
					if (prev_layout_run && prev_layout_run->flags & SKB_LAYOUT_RUN_HAS_END) {
						prev_layout_run->padding.right = layout_is_rtl ? prev_inline_padding.end : prev_inline_padding.start;
						prev_layout_run->bounds.width += prev_layout_run->padding.right;
						cur_x += prev_layout_run->padding.right;
						layout_run->bounds.x = cur_x;
					}
					layout_run->padding.left = layout_is_rtl ? inline_padding.start : inline_padding.end;
					layout_run->bounds.width += layout_run->padding.left;
					cur_x += layout_run->padding.left;
				}
			}
			if (layout_run->flags & SKB_LAYOUT_RUN_HAS_END) {
				if ((ri + 1) == line->layout_run_range.end) {
					layout_run->padding.right = layout_is_rtl ? inline_padding.end : inline_padding.start;
					layout_run->bounds.width += layout_run->padding.right;
				}
			}

			if (layout_run->flags & SKB_LAYOUT_RUN_IS_LIST_MARKER) {
				layout_run->bounds.width += layout_run->padding.left;
				cur_x += layout_run->padding.left;
			}

			if (layout->shape_pieces_count) {
				assert(line->layout_run_range.end - line->layout_run_range.start == 1);
				cur_x += line->bounds.width;
				layout_run->bounds.width += line->bounds.width;
			} else {
				for (int32_t j = layout_run->glyph_range.start; j < layout_run->glyph_range.end; j++) {
					skb_glyph_t* glyph = &layout->glyphs[j];
					glyph->offset_x += cur_x;
					glyph->offset_y += line->baseline;
					cur_x += glyph->advance_x;
					layout_run->bounds.width += glyph->advance_x;
				}
			}

			if (layout_run->flags & SKB_LAYOUT_RUN_IS_LIST_MARKER) {
				layout_run->bounds.width += layout_run->padding.right;
				cur_x += layout_run->padding.right;
			}

			prev_inline_padding = inline_padding;
		}

		start_y += line->bounds.height;
	}

	// Truncate lines
	if ((layout->params.flags & SKB_LAYOUT_PARAMS_IGNORE_OVERFLOW) == 0) {
		const skb_text_overflow_t text_overflow = skb_attributes_get_text_overflow(layout->params.layout_attributes, layout->params.attribute_collection);
		if (text_overflow != SKB_OVERFLOW_NONE && text_overflow != SKB_OVERFLOW_SCROLL) {
			float content_min_x = FLT_MAX;
			float content_max_x = -FLT_MAX;
			bool was_truncated = false;

			for (int32_t li = 0; li < layout->lines_count; li++) {
				skb_layout_line_t* line = &layout->lines[li];

				const float line_truncate_width = (li == 0) ? skb_maxf(0.f, container_width - indent_increment.first_line_increment) : container_width;
				const bool is_last_line_ellipsis = layout->flags & SKB_LAYOUT_IS_TRUNCATED &&  li == (layout->lines_count - 1);

				was_truncated |= skb__truncate_line(layout, li, is_last_line_ellipsis, line_truncate_width, text_overflow, paragraph_padding_left, container_width, horizontal_align);
				content_min_x = skb_minf(content_min_x, line->bounds.x + line->padding_left);
				content_max_x = skb_maxf(content_max_x, line->bounds.x + line->bounds.width - line->padding_right);
			}

			// Update bounds after truncation
			if (was_truncated && layout->lines_count > 0) {
				layout->bounds.x = content_min_x - paragraph_padding_left;
				layout->bounds.width = (content_max_x - content_min_x) + horizontal_padding_start + horizontal_padding_end;
			}
		}
	}

	//
	// Calculate culling bounds
	//
	for (int32_t li = 0; li < layout->lines_count; li++) {
		skb_layout_line_t* line = &layout->lines[li];
		// Guarded ASCII edits leave glyphs and font untouched before the edit,
		// and after an equal-length edit. Retain exact bounds only for matching rows.
		const bool prefix = line->text_range.end <= build_context->culling_edit_start;
		const bool suffix = line->text_range.start >= build_context->culling_edit_end + build_context->edit_delta;
		const int32_t source_delta = suffix ? build_context->edit_delta : 0;
		if (build_context->reusable_culling_layout &&
			li < build_context->reusable_culling_layout->lines_count && (prefix || suffix)) {
			const skb_layout_line_t previous_value = skb_layout_get_line_at(build_context->reusable_culling_layout, li);
			const skb_layout_line_t* previous = &previous_value;
			if (line->text_range.start == previous->text_range.start + source_delta &&
				line->text_range.end == previous->text_range.end + source_delta &&
				line->baseline == previous->baseline &&
				line->bounds.x == previous->bounds.x &&
				line->bounds.y == previous->bounds.y &&
				line->bounds.width == previous->bounds.width &&
				line->bounds.height == previous->bounds.height) {
				line->culling_bounds = previous->culling_bounds;
				line->common_glyph_bounds = previous->common_glyph_bounds;
				continue;
			}
		}
		skb__update_line_culling_bounds(layout, line);
	}

	//
	// Build decorations.
	//
	layout->decorations_count = 0;
	for (int32_t li = 0; li < layout->lines_count; li++)
		skb__build_decorations_for_line(layout, li);
}

static bool skb__add_ellipsis_to_last_line(skb_layout_t* layout)
{
	assert(layout);

	if (layout->lines_count == 0)
		return false;
	const int32_t line_idx = layout->lines_count - 1;

	skb_layout_line_t* line = &layout->lines[line_idx];

	// Returns true if the line is already truncated.
	if (line->flags & SKB_LAYOUT_LINE_IS_TRUNCATED)
		return true;

	const skb_attribute_indent_increment_t indent_increment = skb_attributes_get_indent_increment(layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_align_t horizontal_align = skb_attributes_get_horizontal_align(layout->params.layout_attributes, layout->params.attribute_collection);
	const float paragraph_padding_left = layout->padding.left;

	const bool has_width_constraint = layout->params.layout_width >= 0.f;
	const float layout_width = has_width_constraint ? layout->params.layout_width : layout->bounds.width;
	const float inner_layout_width = skb_maxf(0.f, layout_width - (layout->padding.left + layout->padding.right));

	const float line_truncate_width = (line_idx == 0) ? skb_maxf(0.f, inner_layout_width - indent_increment.first_line_increment) : inner_layout_width;

	if (skb__truncate_line(layout, line_idx, true, line_truncate_width, SKB_OVERFLOW_ELLIPSIS, paragraph_padding_left, inner_layout_width, horizontal_align)) {

		// Update decorations
		skb__clear_decorations_for_line(layout, line_idx);
		skb__build_decorations_for_line(layout, line_idx);

		skb__update_line_culling_bounds(layout, line);

		// Update logical bounds
		float content_min_x = FLT_MAX;
		float content_max_x = -FLT_MAX;

		// Update bounds after trunction
		for (int32_t li = 0; li < layout->lines_count; li++) {
			const skb_layout_line_t* cur_line = &layout->lines[li];
			content_min_x = skb_minf(content_min_x, cur_line->bounds.x + cur_line->padding_left);
			content_max_x = skb_maxf(content_max_x, cur_line->bounds.x + cur_line->bounds.width - cur_line->padding_right);
		}

		layout->bounds.x = content_min_x - paragraph_padding_left;
		layout->bounds.width = (content_max_x - content_min_x) + layout->padding.left + layout->padding.right;

		return true;
	}

	return false;
}

//
// Layout
//

#ifndef SKB_DISABLE_BUDOUX
static void skb__override_line_breaks(skb_layout_t* layout, int32_t start_offset, int32_t end_offset, boundary_iterator_t iter)
{
	// Override line breaks.
	for (int32_t j = start_offset; j < end_offset; j++) {
		layout->text_props[j].flags &= ~SKB_TEXT_PROP_ALLOW_LINE_BREAK;
		// Allow line break before tabs.
		if (layout->text[j] == SKB_CHAR_HORIZONTAL_TAB && j > 0)
			layout->text_props[j-1].flags |= SKB_TEXT_PROP_ALLOW_LINE_BREAK;
	}

	int32_t range_start = 0, range_end = 0;
	while (boundary_iterator_next(&iter, &range_start, &range_end)) {
		// Include white space after the word to be consistent with unibreak.
		// The iterator is fed a substring starting at start_offset, we will need to adjust the iterator to start with start_offset.
		int32_t offset = start_offset + range_end-1;
		while ((offset+1) < layout->text_count && (layout->text_props[offset].flags & SKB_TEXT_PROP_WHITESPACE))
			offset++;
		layout->text_props[offset].flags |= SKB_TEXT_PROP_ALLOW_LINE_BREAK;
	}
}
#endif


static void skb__apply_lang_based_word_breaks(const skb__layout_build_context_t* build_context, skb_layout_t* layout)
{
#ifdef SKB_DISABLE_BUDOUX
	(void)build_context;
	(void)layout;
#else
	// Language based word breaks apply only to Japanese, Han, and Thai scripts.
	bool needs_lang_breaks = false;
	for (int32_t i = 0; i < layout->shaping_runs_count; ++i) {
		const uint8_t script = layout->shaping_runs[i].script;
		if (skb__is_japanese_script(script) || script == SBScriptHANI || script == SBScriptTHAI) {
			needs_lang_breaks = true;
			break;
		}
	}
	if (!needs_lang_breaks)
		return;

	// Language based word breaks. These are applied only to specific sections of script.
	const hb_language_t lang_ja = hb_language_from_string("ja", 2);
	const hb_language_t lang_zh_hant = hb_language_from_string("zh-hant", 7);
	const hb_language_t lang_zh_hans = hb_language_from_string("zh-hans", 7);
	const hb_language_t lang_th = hb_language_from_string("th", 2);

	for (int32_t i = 0; i < layout->shaping_runs_count; ++i) {
		const skb__shaping_run_t* shaping_run = &layout->shaping_runs[i];
		const skb__content_run_t* content_run = &layout->content_runs[shaping_run->content_run_idx];
		const skb_attribute_set_t run_attributes = skb__get_run_attributes(layout, content_run->attributes_range);

		const char* lang = skb_attributes_get_lang(run_attributes, layout->params.attribute_collection);
		const hb_language_t hb_lang = hb_language_from_string(lang, -1);

		if (skb__is_japanese_script(shaping_run->script) && hb_language_matches(lang_ja, hb_lang)) {
			// Merge supported runs into one longer one.
			const int32_t start = shaping_run->text_range.start;
			while ((i+1) < layout->shaping_runs_count && skb__is_japanese_script(layout->shaping_runs[i+1].script))
				i++;
			const int32_t end = layout->shaping_runs[i].text_range.end;
			boundary_iterator_t iter = boundary_iterator_init_ja_utf32(layout->text + start, end - start);
			skb__override_line_breaks(layout, start, end, iter);
		} else if (shaping_run->script == SBScriptHANI && (hb_language_matches(lang_zh_hant, hb_lang) || hb_language_matches(lang_zh_hans, hb_lang))) {
			const int32_t start = shaping_run->text_range.start;
			const int32_t end = shaping_run->text_range.end;
			boundary_iterator_t iter = {0};
			if (hb_language_matches(hb_lang, lang_zh_hans))
				iter = boundary_iterator_init_zh_hans_utf32(layout->text + start, end - start);
			else
				iter = boundary_iterator_init_zh_hant_utf32(layout->text + start, end - start);
			skb__override_line_breaks(layout, start, end, iter);
		} else if (shaping_run->script == SBScriptTHAI && hb_language_matches(lang_th, hb_lang)) {
			const int32_t start = shaping_run->text_range.start;
			const int32_t end = shaping_run->text_range.end;
			boundary_iterator_t iter = boundary_iterator_init_th_utf32(layout->text + start, end - start);
			skb__override_line_breaks(layout, start, end, iter);
		}
	}
#endif
}


static bool skb__allow_letter_spacing(uint8_t script)
{
	// These scripts have cursive connection, and can't handle letter spacing.
	switch (script) {
		case SBScriptARAB:	// Arabic
		case SBScriptNKOO:	// Nko
		case SBScriptPHLP:	// Psalter_Pahlavi
		case SBScriptMAND:	// Mandaic
		case SBScriptMONG:	// Mongolian
		case SBScriptPHAG:	// Phags_Pa
		case SBScriptDEVA:	// Devanagari
		case SBScriptBENG:	// Bengali
		case SBScriptGURU:	// Gurmukhi
		case SBScriptMODI:	// Modi
		case SBScriptSHRD:	// Sharada
		case SBScriptSYLO:	// Syloti_Nagric
		case SBScriptTIRH:	// Tirhuta
		case SBScriptOGAM:	// Ogham
			return false;
	}
	return true;
}

static void skb__build_layout(skb__layout_build_context_t* build_context, skb_layout_t* layout)
{
	// Itemize text into runs of same direction and script. A run of emojis is treated the same as script.
	skb__itemize(build_context, layout);

	// Apply run attribs to text properties
	for (int32_t i = 0; i < layout->shaping_runs_count; ++i) {
		const skb__shaping_run_t* shaping_run = &layout->shaping_runs[i];
		for (int32_t j = shaping_run->text_range.start; j < shaping_run->text_range.end; j++) {
			SKB_SET_FLAG(layout->text_props[j].flags, SKB_TEXT_PROP_EMOJI, shaping_run->is_emoji);
			layout->text_props[j].script = shaping_run->script;
		}
	}

	// Handle word breaks for languages what do not have word break characters.
	skb__apply_lang_based_word_breaks(build_context, layout);

	// Shape runs
	layout->clusters_count = 0;
	layout->glyphs_count = 0;

	static SKB_THREAD_LOCAL hb_buffer_t* s_hb_buffer = NULL;
	hb_buffer_t* buffer = s_hb_buffer;

	skb_attribute_inline_padding_t prev_inline_padding = {0};

	for (int32_t i = 0; i < layout->shaping_runs_count; ++i) {
		skb__shaping_run_t* shaping_run = &layout->shaping_runs[i];
		const skb__content_run_t* content_run = &layout->content_runs[shaping_run->content_run_idx];
		const skb_attribute_set_t content_run_attributes = skb__get_run_attributes(layout, content_run->attributes_range);

		// Check if this run is a replacement object.
		if (content_run->type == SKB_CONTENT_RUN_OBJECT || content_run->type == SKB_CONTENT_RUN_ICON) {
			// Add the replacement object as a glyph.

			SKB_ARRAY_RESERVE(layout->glyphs, layout->glyphs_count + 1);
			skb_glyph_t* glyph = &layout->glyphs[layout->glyphs_count++];
			glyph->gid = 0;
			glyph->offset_x = 0.f;
			glyph->offset_y = 0.f;
			glyph->advance_x = content_run->content_width;
			shaping_run->glyph_range.start = layout->glyphs_count-1;
			shaping_run->glyph_range.end = layout->glyphs_count;

			SKB_ARRAY_RESERVE(layout->clusters, layout->clusters_count + 1);
			skb_cluster_t* cluster = &layout->clusters[layout->clusters_count++];
			cluster->text_offset = shaping_run->text_range.start;
			cluster->text_count = (uint8_t)(shaping_run->text_range.end - shaping_run->text_range.start);
			cluster->glyphs_offset = layout->glyphs_count - 1;
			cluster->glyphs_count = 1;
			shaping_run->cluster_range.start = layout->clusters_count-1;
			shaping_run->cluster_range.end = layout->clusters_count;

		} else {
			if (!buffer) {
				s_hb_buffer = hb_buffer_create();
				buffer = s_hb_buffer;
			}
			hb_buffer_clear_contents(buffer);
			skb__shape_run(build_context, layout, shaping_run, content_run, buffer, &shaping_run->font_handle, 1, 0);

			// Apply letter and word spacing
			const float letter_spacing = skb_attributes_get_letter_spacing(content_run_attributes, layout->params.attribute_collection);
			const float word_spacing = skb_attributes_get_word_spacing(content_run_attributes, layout->params.attribute_collection);

			if (letter_spacing != 0.f || word_spacing != 0.f) {
				for (int32_t ci = shaping_run->cluster_range.start; ci < shaping_run->cluster_range.end; ci++) {
					const skb_cluster_t* cluster = &layout->clusters[ci];

					// Apply spacing at the end of a glyph cluster.
					skb_glyph_t* glyph = &layout->glyphs[cluster->glyphs_offset + cluster->glyphs_count - 1];
					const skb_text_property_t text_props = layout->text_props[cluster->text_offset + cluster->text_count - 1];

					// Apply letter spacing for each grapheme.
					if (text_props.flags & SKB_TEXT_PROP_GRAPHEME_BREAK) {
						if ((text_props.flags & SKB_TEXT_PROP_WHITESPACE) || skb__allow_letter_spacing(text_props.script))
							glyph->advance_x += letter_spacing;
					}

					// Apply word spacing for each white space.
					if (text_props.flags & SKB_TEXT_PROP_WHITESPACE)
						glyph->advance_x += word_spacing;
				}
			}
		}

		// Update inline padding for shaping run.
		skb_attribute_inline_padding_t inline_padding = skb_attributes_get_inline_padding(content_run_attributes, layout->params.attribute_collection);

		skb__shaping_run_t* prev_shaping_run = (i > 0) ? &layout->shaping_runs[i-1] : NULL;
		const skb__content_run_t* prev_content_run = prev_shaping_run ? &layout->content_runs[prev_shaping_run->content_run_idx] : NULL;

		const bool are_same_run = prev_content_run
			&& prev_content_run->content_id == content_run->content_id
			&& skb__equals_inline_padding(&prev_inline_padding, &inline_padding);

		if (!are_same_run) {
			if (prev_shaping_run)
				prev_shaping_run->padding_start = prev_inline_padding.start;
			shaping_run->padding_end = inline_padding.end;
		}
		if (i+1 >= layout->shaping_runs_count) {
			shaping_run->padding_start = inline_padding.start;
		}

		prev_inline_padding = inline_padding;
	}

	layout->shaped_glyphs_count = 0;
	layout->shaped_clusters_count = 0;
	if (layout->params.flags & SKB_LAYOUT_PARAMS_KEEP_SHAPE) {
		SKB_ARRAY_RESERVE(layout->shaped_glyphs, layout->glyphs_count);
		memcpy(layout->shaped_glyphs, layout->glyphs, (size_t)layout->glyphs_count * sizeof(skb_glyph_t));
		layout->shaped_glyphs_count = layout->glyphs_count;
		layout->shaped_clusters_count = layout->clusters_count;
	}

	// Break layout to lines.
	skb__layout_lines(build_context, layout);

	// There are freed in the order they are allocated so that the allocations get unwound.
	if (build_context->emoji_types_buffer)
		SKB_TEMP_FREE(build_context->temp_alloc, build_context->emoji_types_buffer);
}


//
// API
//

static void skb__copy_params_attributes(skb_layout_t* layout, const skb_layout_params_t* params)
{
	// Copy flattened layout attributes
	int32_t layout_attribute_count = skb_attributes_get_copy_flat_count(params->layout_attributes);
	if (layout_attribute_count > 0) {
		SKB_ARRAY_RESERVE(layout->attributes, layout->attributes_count + layout_attribute_count);
		skb_attribute_t* layout_attributes = layout->attributes + layout->attributes_count;
		layout->attributes_count += layout_attribute_count;

		skb_attributes_copy_flat(params->layout_attributes, layout_attributes, layout_attribute_count);
		layout->params.layout_attributes.attributes = layout_attributes;
		layout->params.layout_attributes.attributes_count = layout_attribute_count;
	}
}

bool skb_layout_add_ellipsis_to_last_line(skb_layout_t* layout)
{
	skb__materialize_rows(layout);
	if (layout->shape_pieces_count)
		skb__materialize_shape_for_reflow(layout, true);
	if (layout->shape_block && layout->shape_block->references > 1) {
		// Unlike reset, ellipsis preserves existing content: copy shared buffers.
		skb__shape_cache_t copy = {
			.text = skb_malloc((size_t)layout->text_count * sizeof(*layout->text)),
			.properties = skb_malloc((size_t)layout->text_count * sizeof(*layout->text_props)),
			.glyphs = skb_malloc((size_t)layout->glyphs_count * sizeof(*layout->glyphs)),
			.clusters = skb_malloc((size_t)layout->clusters_count * sizeof(*layout->clusters)),
		};
		memcpy(copy.text, layout->text, (size_t)layout->text_count * sizeof(*layout->text));
		memcpy(copy.properties, layout->text_props, (size_t)layout->text_count * sizeof(*layout->text_props));
		memcpy(copy.glyphs, layout->glyphs, (size_t)layout->glyphs_count * sizeof(*layout->glyphs));
		memcpy(copy.clusters, layout->clusters, (size_t)layout->clusters_count * sizeof(*layout->clusters));
		skb__detach_shape(layout, true);
		layout->text = copy.text;
		layout->text_props = copy.properties;
		layout->glyphs = copy.glyphs;
		layout->clusters = copy.clusters;
		layout->text_cap = layout->text_count;
		layout->glyphs_cap = layout->glyphs_count;
		layout->clusters_cap = layout->clusters_count;
	} else {
		skb__detach_shape(layout, true);
	}
	const bool result = skb__add_ellipsis_to_last_line(layout);
	skb__retain_flat_shape(layout);
	return result;
}

skb_layout_t skb_layout_make_empty(void)
{
	return (skb_layout_t) { .should_free_instance = false, };
}

skb_layout_t* skb_layout_create(const skb_layout_params_t* params)
{
	skb_layout_t* layout = skb_malloc(sizeof(skb_layout_t));
	SKB_ZERO_STRUCT(layout);

	if (params) {
		layout->params = *params;
		layout->params.layout_attributes = (skb_attribute_set_t){0};
		skb__copy_params_attributes(layout, params);
	}

	layout->should_free_instance = true;
	layout->generation = 1;

	return layout;
}

skb_layout_t* skb_layout_create_utf8(skb_temp_alloc_t* temp_alloc, const skb_layout_params_t* params, const char* text, int32_t text_count, skb_attribute_set_t attributes)
{
	const skb_content_run_t run = skb_content_run_make_utf8(text, text_count, attributes, 0);
	return skb_layout_create_from_runs(temp_alloc, params, &run, 1);
}

skb_layout_t* skb_layout_create_utf32(skb_temp_alloc_t* temp_alloc, const skb_layout_params_t* params, const uint32_t* text, int32_t text_count, skb_attribute_set_t attributes)
{
	const skb_content_run_t run = skb_content_run_make_utf32(text, text_count, attributes, 0);
	return skb_layout_create_from_runs(temp_alloc, params, &run, 1);
}

skb_layout_t* skb_layout_create_from_runs(skb_temp_alloc_t* temp_alloc, const skb_layout_params_t* params, const skb_content_run_t* runs, int32_t runs_count)
{
	skb_layout_t* layout = skb_layout_create(params);
	skb_layout_set_from_runs(layout, temp_alloc, params, runs, runs_count);
	return layout;
}

skb_layout_t* skb_layout_create_from_text(skb_temp_alloc_t* temp_alloc, const skb_layout_params_t* params, const skb_text_t* text, skb_attribute_set_t attributes)
{
	skb_layout_t* layout = skb_layout_create(params);
	skb_layout_set_from_text(layout, temp_alloc, params, text, attributes);
	return layout;
}

void skb_layout_set_utf8(skb_layout_t* layout, skb_temp_alloc_t* temp_alloc, const skb_layout_params_t* params, const char* text, int32_t text_count, skb_attribute_set_t attributes)
{
	const skb_content_run_t run = skb_content_run_make_utf8(text, text_count, attributes, 0);
	skb_layout_set_from_runs(layout, temp_alloc, params, &run, 1);
}

void skb_layout_set_utf32(skb_layout_t* layout, skb_temp_alloc_t* temp_alloc, const skb_layout_params_t* params, const uint32_t* text, int32_t text_count, skb_attribute_set_t attributes)
{
	const skb_content_run_t run = skb_content_run_make_utf32(text, text_count, attributes, 0);
	skb_layout_set_from_runs(layout, temp_alloc, params, &run, 1);
}

void skb_layout_reset(skb_layout_t* layout)
{
	assert(layout);
	layout->ascii_shape_valid = layout->ascii_rows_valid = layout->ascii_no_line_breaks = false;
	layout->reflow_measured_clusters = 0;
	layout->reflowed_rows = layout->reused_prefix_rows = layout->reused_suffix_rows = 0;
	skb__detach_shape(layout, true);
	skb__detach_rows(layout, true);

	layout->params = (skb_layout_params_t){0};
	layout->bounds = (skb_rect2_t){0};
	layout->padding = (skb_padding2_t){0};
	layout->advance_y = 0.f;
	layout->resolved_direction = SKB_DIRECTION_AUTO;

	// Reset without freeing memory.
	layout->text_count = 0;
	layout->content_runs_count = 0;
	layout->attributes_count = 0;
	layout->shaping_runs_count = 0;
	layout->glyphs_count = 0;
	layout->clusters_count = 0;
	layout->lines_count = 0;
	layout->layout_runs_count = 0;
	layout->decorations_count = 0;
	layout->shaped_glyphs_count = 0;
	layout->shaped_clusters_count = 0;
	layout->generation = layout->generation == UINT64_MAX ? 1 : layout->generation + 1;
}


static void skb__reserve_text(skb_layout_t* layout, int32_t text_count)
{
	if (text_count > layout->text_cap) {
		layout->text_cap = text_count;
		layout->text = skb_realloc(layout->text, layout->text_cap * sizeof(uint32_t));
		assert(layout->text);
		layout->text_props = skb_realloc(layout->text_props, layout->text_cap * sizeof(skb_text_property_t));
		assert(layout->text_props);
	}
}

static int32_t skb__append_text_utf8(skb_layout_t* layout, const char* utf8, int32_t utf8_len)
{
	if (utf8_len < 0) utf8_len = utf8 ? (int32_t)strlen(utf8) : 0;
	const int32_t new_text_offset = layout->text_count;
	const int32_t new_text_count = skb_utf8_to_utf32(utf8, utf8_len, NULL, 0);
	if (!new_text_count)
		return new_text_count;

	layout->text_count += new_text_count;
	skb__reserve_text(layout, layout->text_count);

	// Convert utf-8 to utf-32 codepoints.
	skb_utf8_to_utf32(utf8, utf8_len, layout->text + new_text_offset, new_text_count);

	memset(layout->text_props + new_text_offset, 0, new_text_count * sizeof(skb_text_property_t));

	return new_text_count;
}

static int32_t skb__append_text_utf32(skb_layout_t* layout, const uint32_t* utf32, int32_t utf32_len)
{
	if (utf32_len < 0) utf32_len = utf32 ? skb_utf32_strlen(utf32) : 0;
	const int32_t new_text_offset = layout->text_count;
	const int32_t new_text_count = utf32_len;
	if (!new_text_count)
		return new_text_count;

	layout->text_count += new_text_count;
	skb__reserve_text(layout, layout->text_count);

	memcpy(layout->text + new_text_offset, utf32, new_text_count * sizeof(uint32_t));
	memset(layout->text_props + new_text_offset, 0, new_text_count * sizeof(skb_text_property_t));

	return utf32_len;
}

static void skb__init_text_props(skb_temp_alloc_t* temp_alloc, const char* lang, const uint32_t* text, skb_text_property_t* text_props, int32_t text_count)
{
	if (!text_count)
		return;

	if (skb__is_pure_ascii_with_lf(text, text_count)) {
		// Exact UAX #29 grapheme breaks (every printable ASCII char and LF is a break; no CR present)
		// and Unicode general category flags (space is Zs separator, ASCII P* codepoints are punctuation,
		// LF is Cc control).
		enum {
			G = SKB_TEXT_PROP_GRAPHEME_BREAK,
			GW = SKB_TEXT_PROP_GRAPHEME_BREAK | SKB_TEXT_PROP_WHITESPACE,
			GP = SKB_TEXT_PROP_GRAPHEME_BREAK | SKB_TEXT_PROP_PUNCTUATION,
			GC = SKB_TEXT_PROP_GRAPHEME_BREAK | SKB_TEXT_PROP_CONTROL,
		};
		static const uint8_t k_ascii_props[95] = {
			/* 0x20..0x2F: ' ' ! " # $ % & ' ( ) * + , - . / */
			GW, GP, GP, GP, G, GP, GP, GP, GP, GP, GP, G, GP, GP, GP, GP,
			/* 0x30..0x3F: 0-9 : ; < = > ? */
			G, G, G, G, G, G, G, G, G, G, GP, GP, G, G, G, GP,
			/* 0x40..0x4F: @ A-O */
			GP, G, G, G, G, G, G, G, G, G, G, G, G, G, G, G,
			/* 0x50..0x5F: P-Z [ \ ] ^ _ */
			G, G, G, G, G, G, G, G, G, G, G, GP, GP, GP, G, GP,
			/* 0x60..0x6F: ` a-o */
			G, G, G, G, G, G, G, G, G, G, G, G, G, G, G, G,
			/* 0x70..0x7E: p-z { | } ~ */
			G, G, G, G, G, G, G, G, G, G, G, GP, G, GP, G,
		};
		_Static_assert(sizeof(k_ascii_props) == 95, "ASCII property table covers 0x20..0x7E");

		bool is_alnum_space_lf_only = true;
		for (int32_t i = 0; i < text_count; i++) {
			const uint32_t c = text[i];
			if (c == '\n') {
				text_props[i].flags |= GC;
			} else {
				text_props[i].flags |= k_ascii_props[c - 0x20u];
				if (!((c == ' ') || ((c - '0') <= 9u) || (((c | 0x20u) - 'a') <= 25u)))
					is_alnum_space_lf_only = false;
			}
		}

		if (is_alnum_space_lf_only) {
			// Exact UAX #29 word breaks (WB2, WB3a, WB3b, WB3d, WB5, WB8, WB9, WB10) and UAX #14 line breaks
			// (LB4, LB5, LB6, LB7, LB23, LB25, LB28; leading space as WJ+SP -> IND_BRK after SP;
			// trailing LF -> MUSTBREAK, other trailing char -> INDETERMINATE).
			for (int32_t i = 0; i < text_count - 1; i++) {
				const uint32_t cur = text[i];
				const uint32_t next = text[i + 1];
				if (cur == '\n') {
					text_props[i].flags |= SKB_TEXT_PROP_WORD_BREAK | SKB_TEXT_PROP_MUST_LINE_BREAK;
				} else if (next == '\n') {
					text_props[i].flags |= SKB_TEXT_PROP_WORD_BREAK;
				} else {
					const bool cur_space = (cur == ' ');
					const bool next_space = (next == ' ');
					if (cur_space != next_space) {
						text_props[i].flags |= SKB_TEXT_PROP_WORD_BREAK;
						if (cur_space)
							text_props[i].flags |= SKB_TEXT_PROP_ALLOW_LINE_BREAK;
					}
				}
			}
			text_props[text_count - 1].flags |= SKB_TEXT_PROP_WORD_BREAK;
			if (text[text_count - 1] == '\n')
				text_props[text_count - 1].flags |= SKB_TEXT_PROP_MUST_LINE_BREAK;
			return;
		}

		char* breaks = SKB_TEMP_ALLOC(temp_alloc, char, text_count);

		set_wordbreaks_utf32(text, text_count, lang, breaks);
		for (int32_t i = 0; i < text_count; i++) {
			if (breaks[i] == WORDBREAK_BREAK)
				text_props[i].flags |= SKB_TEXT_PROP_WORD_BREAK;
		}

		set_linebreaks_utf32(text, text_count, lang, breaks);
		for (int32_t i = 0; i < text_count; i++) {
			if (breaks[i] == LINEBREAK_MUSTBREAK)
				text_props[i].flags |= SKB_TEXT_PROP_MUST_LINE_BREAK;
			else if (breaks[i] == LINEBREAK_ALLOWBREAK)
				text_props[i].flags |= SKB_TEXT_PROP_ALLOW_LINE_BREAK;
		}

		SKB_TEMP_FREE(temp_alloc, breaks);
		return;
	}

	char* breaks = SKB_TEMP_ALLOC(temp_alloc, char, text_count);

	set_graphemebreaks_utf32(text, text_count, lang, breaks);
	for (int i = 0; i < text_count; i++) {
		if (breaks[i] == GRAPHEMEBREAK_BREAK)
			text_props[i].flags |= SKB_TEXT_PROP_GRAPHEME_BREAK;
	}

	set_wordbreaks_utf32(text, text_count, lang, breaks);
	for (int i = 0; i < text_count; i++) {
		if (breaks[i] == WORDBREAK_BREAK)
			text_props[i].flags |= SKB_TEXT_PROP_WORD_BREAK;
	}

	set_linebreaks_utf32(text, text_count, lang, breaks);
	for (int i = 0; i < text_count; i++) {
		if (breaks[i] == LINEBREAK_MUSTBREAK)
			text_props[i].flags |= SKB_TEXT_PROP_MUST_LINE_BREAK;
		if (breaks[i] == LINEBREAK_ALLOWBREAK)
			text_props[i].flags |= SKB_TEXT_PROP_ALLOW_LINE_BREAK;
		// Allow line break before tabs.
		if (text[i] == SKB_CHAR_HORIZONTAL_TAB && i > 0)
			text_props[i-1].flags |= SKB_TEXT_PROP_ALLOW_LINE_BREAK;
	}

	for (int i = 0; i < text_count; i++) {
		SBGeneralCategory category = SBCodepointGetGeneralCategory(text[i]);
		SKB_SET_FLAG(text_props[i].flags, SKB_TEXT_PROP_CONTROL, category == SBGeneralCategoryCC);
		SKB_SET_FLAG(text_props[i].flags, SKB_TEXT_PROP_WHITESPACE, SBGeneralCategoryIsSeparator(category));
		SKB_SET_FLAG(text_props[i].flags, SKB_TEXT_PROP_PUNCTUATION, SBGeneralCategoryIsPunctuation(category));
	}

	SKB_TEMP_FREE(temp_alloc, breaks);
}

static void skb__init_text_props_from_attributes(skb_temp_alloc_t* temp_alloc, skb_layout_t* layout)
{
	// Init text props for contiguous runs of same language.
	int32_t start_offset = 0;
	int32_t cur_offset = 0;
	const char* prev_lang = NULL;
	for (int32_t i = 0; i < layout->content_runs_count; i++) {
		const skb__content_run_t* content_run = &layout->content_runs[i];
		const skb_attribute_set_t content_run_attributes = skb__get_run_attributes(layout, content_run->attributes_range);

		const char* run_lang = skb_attributes_get_lang(content_run_attributes, layout->params.attribute_collection);

		if (run_lang != prev_lang) {
			if (cur_offset > start_offset)
				skb__init_text_props(temp_alloc, prev_lang, layout->text + start_offset, layout->text_props + start_offset, cur_offset - start_offset);
			prev_lang = run_lang;
			start_offset = cur_offset;
		}
		cur_offset = content_run->text_range.end;
	}
	if (cur_offset > start_offset)
		skb__init_text_props(temp_alloc, prev_lang, layout->text + start_offset, layout->text_props + start_offset, cur_offset - start_offset);
}

typedef struct skb__text_to_runs_context_t {
	skb_content_run_t* content_runs;
	int32_t content_runs_count;
	int32_t content_runs_cap;
	skb_attribute_set_t attributes;
	skb_temp_alloc_t* temp_alloc;
	int32_t base_content_id;
} skb__text_to_runs_context_t;

static void skb__iter_text_run(const skb_text_t* text, skb_text_range_t range, skb_attribute_span_t** active_spans, int32_t active_spans_count, void* context)
{
	skb__text_to_runs_context_t* ctx = context;

	const uint32_t* utf32 = skb_text_get_utf32(text);

	SKB_TEMP_RESERVE(ctx->temp_alloc, ctx->content_runs, ctx->content_runs_count + 1);
	skb_content_run_t* run = &ctx->content_runs[ctx->content_runs_count++];

	skb_attribute_set_t run_attributes = {
		.parent_set = &ctx->attributes,
	};

	intptr_t content_id = 0;

	if (active_spans_count > 0) {
		skb_attribute_t* attributes = SKB_TEMP_ALLOC(ctx->temp_alloc, skb_attribute_t, active_spans_count);

		uint8_t all_priority_mask = 0;
		for (int32_t i = 0; i < active_spans_count; i++) {
			const uint8_t priority_mask = active_spans[i]->flags & (SKB_ATTRIBUTE_SPAN_PRIORITY_LOW |SKB_ATTRIBUTE_SPAN_PRIORITY_HIGH);
			all_priority_mask |= priority_mask;
		}

		int32_t index = 0;

		// Low priority
		if (all_priority_mask & SKB_ATTRIBUTE_SPAN_PRIORITY_LOW) {
			for (int32_t i = 0; i < active_spans_count; i++) {
				const uint8_t priority_mask = active_spans[i]->flags & (SKB_ATTRIBUTE_SPAN_PRIORITY_LOW |SKB_ATTRIBUTE_SPAN_PRIORITY_HIGH);
				all_priority_mask |= priority_mask;
				if (priority_mask == SKB_ATTRIBUTE_SPAN_PRIORITY_LOW)
					attributes[index++] = active_spans[i]->attribute;
			}
		}
		// Normal priority
		for (int32_t i = 0; i < active_spans_count; i++) {
			const uint8_t priority_mask = active_spans[i]->flags & (SKB_ATTRIBUTE_SPAN_PRIORITY_LOW |SKB_ATTRIBUTE_SPAN_PRIORITY_HIGH);
			if (priority_mask == 0)
				attributes[index++] = active_spans[i]->attribute;
		}
		// High priority
		if (all_priority_mask & SKB_ATTRIBUTE_SPAN_PRIORITY_HIGH) {
			for (int32_t i = 0; i < active_spans_count; i++) {
				const uint8_t priority_mask = active_spans[i]->flags & (SKB_ATTRIBUTE_SPAN_PRIORITY_LOW |SKB_ATTRIBUTE_SPAN_PRIORITY_HIGH);
				if (priority_mask == SKB_ATTRIBUTE_SPAN_PRIORITY_HIGH)
					attributes[index++] = active_spans[i]->attribute;
			}
		}
		assert(index == active_spans_count);

		run_attributes.attributes = attributes;
		run_attributes.attributes_count = active_spans_count;

		for (int32_t i = 0; i < active_spans_count; i++) {
			if (active_spans[i]->flags & SKB_ATTRIBUTE_SPAN_TEXT_POSITION_TO_CONTENT_ID)
				content_id = active_spans[i]->text_range.start + ctx->base_content_id;
		}
	}

	*run = skb_content_run_make_utf32(utf32 + range.start.offset, range.end.offset - range.start.offset, run_attributes, content_id);
}

void skb_layout_set_from_text(skb_layout_t* layout, skb_temp_alloc_t* temp_alloc, const skb_layout_params_t* params, const skb_text_t* text, skb_attribute_set_t attributes)
{
	assert(layout);
	assert(params);

	skb_temp_alloc_mark_t mark = skb_temp_alloc_save(temp_alloc);

	skb__text_to_runs_context_t ctx = {
		.temp_alloc = temp_alloc,
		.attributes = attributes,
		.base_content_id = layout->params.text_content_id_base,
	};
	SKB_TEMP_RESERVE(temp_alloc, ctx.content_runs, 16);

	skb_text_iterate_attribute_runs(text, skb__iter_text_run, &ctx);

	skb_layout_set_from_runs(layout, temp_alloc, params, ctx.content_runs, ctx.content_runs_count);

	skb_temp_alloc_restore(temp_alloc, mark);
}

void skb_layout_set_from_runs(skb_layout_t* layout, skb_temp_alloc_t* temp_alloc, const skb_layout_params_t* params, const skb_content_run_t* runs, int32_t runs_count)
{
	assert(layout);
	assert(params);

	skb_layout_reset(layout);

	layout->params = *params;
	layout->params.layout_attributes = (skb_attribute_set_t){0};
	skb__copy_params_attributes(layout, params);

	int32_t* text_counts = SKB_TEMP_ALLOC(temp_alloc, int32_t, runs_count);

	skb__layout_build_context_t build_context = {0};
	build_context.temp_alloc = temp_alloc;

	// Reserve memory for the text and attributes
	int32_t total_text_count = 0;
	int32_t total_attribs_count = 0;
	for (int32_t i = 0; i < runs_count; i++) {
		const skb_content_run_t* run = &runs[i];
		if (run->type == SKB_CONTENT_RUN_UTF8)
			text_counts[i] = runs[i].utf8.text_count >= 0 ? runs[i].utf8.text_count : (int32_t)strlen(runs[i].utf8.text);
		else if (run->type == SKB_CONTENT_RUN_UTF32)
			text_counts[i] = runs[i].utf32.text_count >= 0 ? runs[i].utf32.text_count : skb_utf32_strlen(runs[i].utf32.text);
		else if (run->type == SKB_CONTENT_RUN_OBJECT || run->type == SKB_CONTENT_RUN_ICON)
			text_counts[i] = 1;
		total_text_count += text_counts[i];
		total_attribs_count += skb_attributes_get_copy_flat_count(runs[i].attributes);
	}
	skb__reserve_text(layout, total_text_count);

	// Reserve space for spans and font features.
	SKB_ARRAY_RESERVE(layout->content_runs, runs_count);
	layout->content_runs_count = runs_count;

	SKB_ARRAY_RESERVE(layout->attributes, total_attribs_count);

	for (int32_t i = 0; i < runs_count; i++) {
		const skb_content_run_t* run = &runs[i];

		int32_t offset = layout->text_count;
		int32_t count = 0;

		float content_width = 0.f;
		float content_height = 0.f;
		intptr_t content_data = 0;

		if (run->type == SKB_CONTENT_RUN_UTF8) {
			count = skb__append_text_utf8(layout, run->utf8.text, text_counts[i]);
		} else if (run->type == SKB_CONTENT_RUN_UTF32) {
			count = skb__append_text_utf32(layout, run->utf32.text, text_counts[i]);
		} else if (run->type == SKB_CONTENT_RUN_OBJECT) {
			// Add replacement text.
			const uint32_t object_str = SKB_CHAR_REPLACEMENT_OBJECT;
			count = skb__append_text_utf32(layout, &object_str, 1);
			content_width = run->object.width;
			content_height = run->object.height;
			content_data = run->object.data;
		} else if (run->type == SKB_CONTENT_RUN_ICON) {
			// Add replacement text.
			const uint32_t object_str = SKB_CHAR_REPLACEMENT_OBJECT;
			count = skb__append_text_utf32(layout, &object_str, 1);
			if (layout->params.icon_collection) {
				if (run->icon.icon_handle) {
					const skb_vec2_t icon_size = skb_icon_collection_calc_proportional_size(layout->params.icon_collection, run->icon.icon_handle, run->icon.width, run->icon.height);
					content_width = icon_size.x;
					content_height = icon_size.y;
					content_data = run->icon.icon_handle;
				}
			}
		}

		// Init temporary content run.
		skb__content_run_t* content_run = &layout->content_runs[i];
		SKB_ZERO_STRUCT(content_run);

		content_run->type = run->type;
		content_run->content_id = run->content_id;
		content_run->text_range.start = offset;
		content_run->text_range.end = offset + count;
		content_run->content_width = content_width;
		content_run->content_height = content_height;
		content_run->content_data = content_data;

		// Copy attributes
		int32_t run_attributes_count = skb_attributes_get_copy_flat_count(run->attributes);
		if (run_attributes_count > 0) {
			content_run->attributes_range.start = layout->attributes_count;
			content_run->attributes_range.end = layout->attributes_count + run_attributes_count;

			SKB_ARRAY_RESERVE(layout->attributes, layout->attributes_count + run_attributes_count);
			skb_attribute_t* run_attributes = layout->attributes + layout->attributes_count;
			layout->attributes_count += run_attributes_count;

			skb_attributes_copy_flat(run->attributes, run_attributes, run_attributes_count);
		}
	}

	// Patch layout attributes pointer in case we ended up reallocating attributes above.
	layout->params.layout_attributes.attributes = &layout->attributes[0];

	skb__init_text_props_from_attributes(temp_alloc, layout);

	skb__build_layout(&build_context, layout);
	skb__retain_flat_shape(layout);

	SKB_TEMP_FREE(build_context.temp_alloc, text_counts);
}

static bool skb__verify_ascii_shape(const skb_layout_t* layout)
{
	if (layout->content_runs_count != 1 || layout->shaping_runs_count != 1 ||
		layout->resolved_direction != SKB_DIRECTION_LTR ||
		layout->clusters_count != layout->text_count || layout->glyphs_count != layout->text_count)
		return false;
	const skb__content_run_t* content = &layout->content_runs[0];
	const skb__shaping_run_t* run = &layout->shaping_runs[0];
	if ((content->type != SKB_CONTENT_RUN_UTF8 && content->type != SKB_CONTENT_RUN_UTF32) ||
		content->text_range.start != 0 || content->text_range.end != layout->text_count ||
		run->text_range.start != 0 || run->text_range.end != layout->text_count ||
		run->cluster_range.start != 0 || run->cluster_range.end != layout->text_count ||
		run->glyph_range.start != 0 || run->glyph_range.end != layout->text_count ||
		run->direction != SKB_DIRECTION_LTR || run->is_emoji ||
		run->has_baseline_shift || layout->lines_count <= 0)
		return false;
	int32_t expected = 0;
	for (int32_t row = 0; row < layout->lines_count; ++row) {
		const skb_layout_line_t* line = &layout->lines[row];
		if (line->text_range.start != expected || line->text_range.end < expected ||
			line->text_range.end > layout->text_count)
			return false;
		float x = line->bounds.x;
		for (int32_t i = expected; i < line->text_range.end; ++i) {
			const skb_cluster_t* cluster = &layout->clusters[i];
			const skb_glyph_t* glyph = &layout->glyphs[i];
			if (layout->text[i] < 0x20 || layout->text[i] > 0x7e ||
				cluster->text_offset != i || cluster->text_count != 1 ||
				cluster->glyphs_offset != i || cluster->glyphs_count != 1 ||
				glyph->cluster_idx != i || fabsf(glyph->offset_x - x) > 0.001f ||
				fabsf(glyph->offset_y - line->baseline) > 0.001f)
				return false;
			x += glyph->advance_x;
		}
		expected = line->text_range.end;
	}
	return expected == layout->text_count;
}

static bool skb__verify_ascii_no_line_breaks(const skb_layout_t* layout)
{
	for (int32_t i = 0; i < layout->text_count; ++i) {
		const uint8_t flags = layout->text_props[i].flags;
		if (flags & SKB_TEXT_PROP_WHITESPACE)
			return false;
		if (i + 1 < layout->text_count &&
			(flags & (SKB_TEXT_PROP_ALLOW_LINE_BREAK | SKB_TEXT_PROP_MUST_LINE_BREAK)))
			return false;
	}
	return true;
}

static bool skb__one_ascii_glyph_per_codepoint(const skb_layout_t* layout)
{
	return layout->ascii_shape_valid && layout->text_count == layout->glyphs_count &&
		layout->text_count == layout->clusters_count && layout->lines_count > 0;
}

static bool skb__same_ascii_seam(const skb_layout_t* old, int32_t old_index,
	const skb_layout_t* window, int32_t window_index)
{
	const skb_glyph_t a = skb__layout_shape_glyph_at(old, old_index);
	const skb_glyph_t b = skb__layout_shape_glyph_at(window, window_index);
	const skb_text_property_t pa = skb__layout_text_property_at(old, old_index);
	const skb_text_property_t pb = skb__layout_text_property_at(window, window_index);
	return skb__layout_text_at(old, old_index) == skb__layout_text_at(window, window_index) &&
		a.gid == b.gid && fabsf(a.advance_x - b.advance_x) < 0.001f &&
		pa.flags == pb.flags && pa.script == pb.script;
}

// An equal-length edit with identical advances and break properties cannot
// move any row boundary or glyph origin. Keep the immutable row geometry and
// recalculate only the edited row's glyph-dependent culling bounds.
static bool skb__reuse_ascii_line_geometry(skb_layout_t* next, const skb_layout_t* old,
	const skb_layout_t* window, int32_t context_start)
{
	for (int32_t i = 0; i < window->text_count; ++i) {
		const int32_t old_i = context_start + i;
		if (skb__layout_shape_glyph_at(old, old_i).advance_x != window->glyphs[i].advance_x ||
			skb__layout_text_property_at(old, old_i).flags != window->text_props[i].flags ||
			skb__layout_text_property_at(old, old_i).script != window->text_props[i].script)
			return false;
	}
	next->lines_count = old->lines_count;
	next->layout_runs_count = old->layout_runs_count;
	next->bounds = old->bounds;
	next->padding = old->padding;
	next->advance_y = old->advance_y;
	next->flags = old->flags;
	const int32_t first = skb_layout_get_line_index(old, (skb_text_position_t){.offset = context_start});
	const int32_t end = skb_layout_get_line_index(old,
		(skb_text_position_t){.offset = context_start + window->text_count - 1}) + 1;
	const int32_t count = end - first;
	skb__row_block_t* changed = skb_malloc(sizeof(*changed));
	*changed = (skb__row_block_t){.references = 1, .count = count,
		.lines = skb_malloc((size_t)count * sizeof(*changed->lines)),
		.runs = skb_malloc((size_t)count * sizeof(*changed->runs))};
	for (int32_t i = 0; i < count; ++i) {
		changed->lines[i] = skb_layout_get_line_at(old, first + i);
		changed->runs[i] = skb_layout_get_layout_run_at(old, first + i);
		changed->lines[i].layout_run_range = (skb_range_t){i, i + 1};
	}
	skb__append_row_range(next, old, 0, first);
	skb__append_row_piece(next, changed, 0, first, count, 0);
	skb__append_row_range(next, old, end, old->lines_count);
	for (int32_t i = 0; i < count; ++i) {
		skb_layout_line_t line = skb_layout_get_line_at(next, first + i);
		skb__update_line_culling_bounds(next, &line);
		line.layout_run_range = (skb_range_t){i, i + 1};
		changed->lines[i] = line;
	}
	skb__release_row_block(changed);
	return true;
}

// A variable-width edit can still keep every wrap boundary. Verify each old
// row against the new advances before retaining its geometry; a single moved
// boundary falls back to the general line builder.
static bool skb__reuse_ascii_rows_with_stable_breaks(skb_layout_t* next,
	const skb_layout_t* old, const skb_layout_t* window, int32_t delta)
{
	if ((delta != 1 && delta != -1) || old->lines_count < 3 ||
		old->layout_runs_count != old->lines_count || old->decorations_count != 0 ||
		old->flags != 0 || old->params.layout_width <= 0.f ||
		skb_attributes_get_text_wrap(old->params.layout_attributes,
			old->params.attribute_collection) != SKB_WRAP_WORD_CHAR)
		return false;
	const skb_align_t align = skb_attributes_get_horizontal_align(
		old->params.layout_attributes, old->params.attribute_collection);
	const skb_attribute_paragraph_padding_t padding = skb_attributes_get_paragraph_padding(
		old->params.layout_attributes, old->params.attribute_collection);
	const skb_attribute_indent_increment_t indent = skb_attributes_get_indent_increment(
		old->params.layout_attributes, old->params.attribute_collection);
	if ((align != SKB_ALIGN_START && align != SKB_ALIGN_LEFT) ||
		padding.start != 0.f || padding.end != 0.f ||
		skb_attributes_get_indent_level(old->params.layout_attributes,
			old->params.attribute_collection) != 0 ||
		indent.first_line_increment != 0.f ||
		indent.level_increment != 0.f)
		return false;
	if (!old->ascii_no_line_breaks || !window->ascii_no_line_breaks)
		return false;
	const int32_t last_row = old->lines_count - 1;
	const skb_layout_line_t last_value = skb_layout_get_line_at(old, last_row);
	const skb_layout_line_t* last = &last_value;
	if (last->text_range.end != old->text_count ||
		last->text_range.end - last->text_range.start + delta <= 0)
		return false;
	float* widths = skb_malloc((size_t)old->lines_count * sizeof(*widths));
	bool valid = true;
	int32_t expected = 0;
	for (int32_t row = 0; row < old->lines_count && valid; ++row) {
		const skb_layout_line_t line_value = skb_layout_get_line_at(old, row);
		const skb_layout_line_t* line = &line_value;
		const skb_layout_run_t run_value = skb_layout_get_layout_run_at(old, row);
		const skb_layout_run_t* run = &run_value;
		const int32_t row_end = line->text_range.end + (row == last_row ? delta : 0);
		if (line->text_range.start != expected || row_end <= expected ||
			line->layout_run_range.start != row || line->layout_run_range.end != row + 1 ||
			line->decorations_range.start != line->decorations_range.end ||
			run->glyph_range.start != expected ||
			run->glyph_range.end != line->text_range.end ||
			run->cluster_range.start != expected ||
			run->cluster_range.end != line->text_range.end ||
			line->padding_left != 0.f || line->padding_right != 0.f ||
			run->padding.left != 0.f || run->padding.right != 0.f) {
			valid = false;
			break;
		}
		float width = 0.f;
		for (int32_t i = expected; i < row_end; ++i)
			width += skb__layout_shape_glyph_at(next, i).advance_x;
		widths[row] = width;
		if (width > old->params.layout_width ||
			(row < last_row &&
			 width + skb__layout_shape_glyph_at(next, row_end).advance_x <= old->params.layout_width))
			valid = false;
		expected = row_end;
	}
	if (!valid || expected != next->text_count) {
		skb_free(widths);
		return false;
	}
	skb__copy_rows(next, old);
	next->lines_count = old->lines_count;
	next->layout_runs_count = old->layout_runs_count;
	next->bounds = old->bounds;
	next->padding = old->padding;
	next->advance_y = old->advance_y;
	next->flags = old->flags;
	for (int32_t row = 0; row < next->lines_count; ++row) {
		skb_layout_line_t* line = &next->lines[row];
		skb_layout_run_t* run = &next->layout_runs[row];
		if (row == last_row) {
			line->text_range.end += delta;
			line->last_grapheme_offset += delta;
			run->glyph_range.end += delta;
			run->cluster_range.end += delta;
		}
		line->bounds.width = widths[row];
		run->bounds.width = widths[row];
		float x = line->bounds.x;
		bool same_glyph_geometry = row < last_row &&
			widths[row] == skb_layout_get_line_at(old, row).bounds.width;
		for (int32_t i = line->text_range.start; i < line->text_range.end; ++i) {
			const skb_glyph_t glyph = skb__layout_shape_glyph_at(next, i);
			if (!next->shape_pieces_count) {
				next->glyphs[i].offset_x = x;
				next->glyphs[i].offset_y = line->baseline;
			}
			x += glyph.advance_x;
			if (same_glyph_geometry) {
				const skb_glyph_t previous = skb__layout_shape_glyph_at(old, i);
				if (glyph.gid != previous.gid || glyph.advance_x != previous.advance_x)
					same_glyph_geometry = false;
			}
		}
		if (!same_glyph_geometry)
			skb__update_line_culling_bounds(next, line);
	}
	skb_free(widths);
	return true;
}

static bool skb__verify_indexed_ascii_rows(const skb_layout_t* layout)
{
	if (layout->layout_runs_count != layout->lines_count ||
		layout->decorations_count != 0 || layout->flags != 0)
		return false;
	for (int32_t row = 0; row < layout->lines_count; ++row) {
		const skb_layout_line_t* line = &layout->lines[row];
		const skb_layout_run_t* run = &layout->layout_runs[row];
		if (line->layout_run_range.start != row || line->layout_run_range.end != row + 1 ||
			run->glyph_range.start != line->text_range.start ||
			run->glyph_range.end != line->text_range.end ||
			run->cluster_range.start != line->text_range.start ||
			run->cluster_range.end != line->text_range.end ||
			run->padding.left != 0.f || run->padding.right != 0.f)
			return false;
	}
	return true;
}

static bool skb__can_index_ascii_rows(const skb_layout_t* layout)
{
	return layout->ascii_rows_valid && layout->layout_runs_count == layout->lines_count &&
		layout->decorations_count == 0 && layout->flags == 0;
}

static void skb__materialize_shape_for_reflow(skb_layout_t* layout, bool positions)
{
	assert(layout->shape_pieces_count && !layout->shape_block);
	skb__reserve_text(layout, layout->text_count);
	SKB_ARRAY_RESERVE(layout->glyphs, layout->glyphs_count);
	SKB_ARRAY_RESERVE(layout->clusters, layout->clusters_count);
	for (int32_t span = 0; span < layout->shape_pieces_count; ++span) {
		const skb__shape_piece_t* piece = &layout->shape_pieces[span];
		const int32_t src = piece->source_start, dst = piece->destination_start;
		const size_t count = (size_t)piece->count;
		memcpy(layout->text + dst, piece->block->text + src, count * sizeof(*layout->text));
		memcpy(layout->text_props + dst, piece->block->properties + src, count * sizeof(*layout->text_props));
		memcpy(layout->glyphs + dst, piece->block->glyphs + src, count * sizeof(*layout->glyphs));
		memcpy(layout->clusters + dst, piece->block->clusters + src, count * sizeof(*layout->clusters));
		if (src != dst)
			for (int32_t i = dst; i < dst + piece->count; ++i) {
				layout->glyphs[i].cluster_idx = i;
				layout->clusters[i].text_offset = i;
				layout->clusters[i].glyphs_offset = i;
			}
	}
	if (positions) {
		for (int32_t row = 0; row < layout->lines_count; ++row) {
			const skb_layout_line_t* line = &layout->lines[row];
			float x = line->bounds.x;
			for (int32_t i = line->text_range.start; i < line->text_range.end; ++i) {
				layout->glyphs[i].offset_x = x;
				layout->glyphs[i].offset_y = line->baseline;
				x += layout->glyphs[i].advance_x;
			}
		}
	}
	skb__release_shape_pieces(layout);
}

static inline bool skb__is_unsupported_para_break(uint32_t cp)
{
	return cp == '\r' || cp == 0x000Bu || cp == 0x000Cu ||
		(cp >= 0x001Cu && cp <= 0x001Eu) ||
		cp == 0x0085u || cp == 0x2028u || cp == 0x2029u;
}

static inline bool skb__is_implicit_script(uint32_t cp)
{
	const SBScript s = SBCodepointGetScript(cp);
	return s == SB_SCRIPT_COMMON || s == SB_SCRIPT_INHERITED;
}

static skb_layout_t* skb__try_multiline_paragraph_edit(const skb_layout_t* layout, skb_temp_alloc_t* temp_alloc,
	int32_t start, int32_t end, const char* replacement, int32_t replacement_count)
{
	if (layout->shape_pieces_count != 0 || layout->row_pieces_count != 0 ||
		layout->text_count <= 0 || layout->lines_count <= 0 ||
		layout->decorations_count != 0 || layout->flags != 0 ||
		layout->content_runs_count != 1 || layout->shaping_runs_count <= 1)
		return NULL;

	const skb__content_run_t* content = &layout->content_runs[0];
	if ((content->type != SKB_CONTENT_RUN_UTF8 && content->type != SKB_CONTENT_RUN_UTF32) ||
		content->text_range.start != 0 || content->text_range.end != layout->text_count)
		return NULL;

	if (layout->params.flags & SKB_LAYOUT_PARAMS_IGNORE_MUST_LINE_BREAKS)
		return NULL;

	const bool keep_shape = (layout->params.flags & SKB_LAYOUT_PARAMS_KEEP_SHAPE) != 0;
	if (keep_shape && (!layout->shaped_glyphs ||
		layout->shaped_glyphs_count != layout->glyphs_count ||
		layout->shaped_clusters_count != layout->clusters_count))
		return NULL;

	const skb_attribute_set_t layout_attrs = layout->params.layout_attributes;
	const skb_attribute_collection_t* attr_collection = layout->params.attribute_collection;

	if ((layout->params.flags & SKB_LAYOUT_PARAMS_IGNORE_OVERFLOW) == 0) {
		const skb_text_overflow_t overflow = skb_attributes_get_text_overflow(layout_attrs, attr_collection);
		if (overflow != SKB_OVERFLOW_NONE && overflow != SKB_OVERFLOW_SCROLL)
			return NULL;
	}

	if (skb_attributes_get_vertical_trim(layout_attrs, attr_collection) != SKB_VERTICAL_TRIM_DEFAULT)
		return NULL;

	const bool has_width_constraint = layout->params.layout_width >= 0.f;
	const bool has_height_constraint = layout->params.layout_height >= 0.f;

	const bool layout_is_rtl = skb_is_rtl(layout->resolved_direction);
	const skb_align_t horizontal_align = skb_attributes_get_horizontal_align(layout_attrs, attr_collection);
	const skb_align_t resolved_h_align = skb_get_directional_align(layout_is_rtl, horizontal_align);
	if (!has_width_constraint && resolved_h_align != SKB_ALIGN_LEFT)
		return NULL;

	if (has_height_constraint && (layout->params.flags & SKB_LAYOUT_PARAMS_IGNORE_VERTICAL_ALIGN) == 0) {
		const skb_align_t vertical_align = skb_attributes_get_vertical_align(layout_attrs, attr_collection);
		if (vertical_align != SKB_ALIGN_START && vertical_align != SKB_ALIGN_TOP)
			return NULL;
	}

	const skb_attribute_indent_increment_t indent_increment = skb_attributes_get_indent_increment(layout_attrs, attr_collection);
	if (indent_increment.first_line_increment != 0.f)
		return NULL;

	const int32_t indent_level = skb_attributes_get_indent_level(layout_attrs, attr_collection);
	const skb_attribute_t* list_markers[16];
	const int32_t list_markers_count = skb_attributes_get_by_kind(SKB_ATTRIBUTE_LIST_MARKER, layout_attrs, attr_collection, list_markers, SKB_COUNTOF(list_markers));
	if (list_markers_count > 0) {
		const skb_attribute_list_marker_t* list_marker = &list_markers[indent_level % list_markers_count]->list_marker;
		if (list_marker->style != SKB_LIST_MARKER_NONE)
			return NULL;
	}

	const skb_attribute_set_t run_attrs = skb__get_run_attributes(layout, content->attributes_range);
	const skb_attribute_inline_padding_t inline_padding = skb_attributes_get_inline_padding(run_attrs, attr_collection);
	if (inline_padding.start != 0.f || inline_padding.end != 0.f ||
		inline_padding.top != 0.f || inline_padding.bottom != 0.f)
		return NULL;

	const int32_t rep_cp_count = replacement_count > 0
		? skb_utf8_to_utf32(replacement, replacement_count, NULL, 0)
		: 0;
	if (rep_cp_count < 0 || layout->text_count > INT32_MAX - rep_cp_count)
		return NULL;

	// Locate the '\n'-terminated paragraph span [para_start, para_end) covering [start, end).
	const int32_t start_probe = (start < layout->text_count) ? start : (layout->text_count - 1);
	int32_t para_start = start_probe;
	while (para_start > 0 && layout->text[para_start - 1] != '\n')
		--para_start;

	const int32_t end_probe = (end > start) ? (end - 1) : start_probe;
	int32_t para_end = end_probe + 1;
	while (para_end < layout->text_count && layout->text[para_end - 1] != '\n')
		++para_end;

	// If the edit deletes the trailing '\n' of a non-final paragraph, it merges with the next paragraph.
	if (end > start && para_end < layout->text_count && end == para_end) {
		++para_end;
		while (para_end < layout->text_count && layout->text[para_end - 1] != '\n')
			++para_end;
	}

	const int32_t text_delta = rep_cp_count - (end - start);
	int32_t new_para_len = (para_end - para_start) + text_delta;
	const int32_t new_text_count = layout->text_count + text_delta;

	// If deleting the entire last paragraph (e.g. a trailing empty "\n"), include the previous paragraph.
	if (new_para_len == 0 && para_start > 0) {
		--para_start;
		while (para_start > 0 && layout->text[para_start - 1] != '\n')
			--para_start;
		new_para_len = (para_end - para_start) + text_delta;
	}

	if (para_end <= para_start || para_start < 0 || para_end > layout->text_count)
		return NULL;
	if (start < para_start || end > para_end)
		return NULL;
	if (para_end < layout->text_count && (end >= para_end || layout->text[para_end - 1] != '\n'))
		return NULL;
	if (new_para_len <= 0 || new_text_count <= 0)
		return NULL;
	if (para_start == 0 && para_end == layout->text_count)
		return NULL;

	// Bound the reshaped span to at most 2 '\n'-delimited paragraphs and reject non-LF paragraph breaks.
	int32_t spanned_paras = 1;
	for (int32_t i = para_start; i < para_end; ++i) {
		const uint32_t cp = layout->text[i];
		if (skb__is_unsupported_para_break(cp))
			return NULL;
		if (cp == '\n' && i + 1 < para_end)
			++spanned_paras;
	}
	if (spanned_paras > 2)
		return NULL;

	// Locate the shaping run range [first_srun, last_srun) matching [para_start, para_end).
	// A single Unicode paragraph can span multiple shaping runs (mixed scripts, bidi, emoji, fallback fonts).
	int32_t sr_lo = 0, sr_hi = layout->shaping_runs_count;
	while (sr_lo < sr_hi) {
		const int32_t mid = sr_lo + (sr_hi - sr_lo) / 2;
		if (layout->shaping_runs[mid].text_range.start < para_start)
			sr_lo = mid + 1;
		else
			sr_hi = mid;
	}
	const int32_t first_srun = sr_lo;
	if (first_srun >= layout->shaping_runs_count || layout->shaping_runs[first_srun].text_range.start != para_start)
		return NULL;

	int32_t last_srun = first_srun + 1;
	while (last_srun < layout->shaping_runs_count && layout->shaping_runs[last_srun].text_range.start < para_end)
		++last_srun;
	if (layout->shaping_runs[last_srun - 1].text_range.end != para_end)
		return NULL;
	if (last_srun < layout->shaping_runs_count && layout->shaping_runs[last_srun].text_range.start != para_end)
		return NULL;
	if (first_srun == 0 && last_srun == layout->shaping_runs_count)
		return NULL;

	// Locate the visual line range [first_line, last_line) belonging to this paragraph span.
	int32_t fl_lo = 0, fl_hi = layout->lines_count;
	while (fl_lo < fl_hi) {
		const int32_t mid = fl_lo + (fl_hi - fl_lo) / 2;
		if (layout->lines[mid].text_range.start < para_start)
			fl_lo = mid + 1;
		else
			fl_hi = mid;
	}
	const int32_t first_line = fl_lo;
	if (first_line >= layout->lines_count || layout->lines[first_line].text_range.start != para_start)
		return NULL;

	int32_t last_line = first_line + 1;
	if (para_end == layout->text_count) {
		last_line = layout->lines_count;
	} else {
		while (last_line < layout->lines_count && layout->lines[last_line].text_range.start < para_end)
			++last_line;
		if (layout->lines[last_line - 1].text_range.end != para_end)
			return NULL;
		if (last_line < layout->lines_count && layout->lines[last_line].text_range.start != para_end)
			return NULL;
	}

	const int32_t old_glyph_start = layout->shaping_runs[first_srun].glyph_range.start;
	const int32_t old_glyph_end = layout->shaping_runs[last_srun - 1].glyph_range.end;
	const int32_t old_cluster_start = layout->shaping_runs[first_srun].cluster_range.start;
	const int32_t old_cluster_end = layout->shaping_runs[last_srun - 1].cluster_range.end;
	// The document's empty last line has no runs (an empty range at 0): the runs end with the line before it.
	int32_t old_last_run_line = last_line - 1;
	if (old_last_run_line > first_line && skb_range_is_empty(layout->lines[old_last_run_line].layout_run_range))
		--old_last_run_line;
	const int32_t old_lrun_start = layout->lines[first_line].layout_run_range.start;
	const int32_t old_lrun_end = layout->lines[old_last_run_line].layout_run_range.end;

	if (old_glyph_start < 0 || old_glyph_end < old_glyph_start || old_glyph_end > layout->glyphs_count ||
		old_cluster_start < 0 || old_cluster_end < old_cluster_start || old_cluster_end > layout->clusters_count ||
		old_lrun_start < 0 || old_lrun_end < old_lrun_start || old_lrun_end > layout->layout_runs_count)
		return NULL;
	if (first_srun > 0 && (layout->shaping_runs[first_srun - 1].glyph_range.end != old_glyph_start ||
		layout->shaping_runs[first_srun - 1].cluster_range.end != old_cluster_start))
		return NULL;
	if (last_srun < layout->shaping_runs_count && (layout->shaping_runs[last_srun].glyph_range.start != old_glyph_end ||
		layout->shaping_runs[last_srun].cluster_range.start != old_cluster_end))
		return NULL;

	// Build the edited paragraph span directly in UTF-32 and shape ONLY those paragraph(s).
	uint32_t* para_utf32 = SKB_TEMP_ALLOC(temp_alloc, uint32_t, new_para_len);
	const int32_t prefix_para_len = start - para_start;
	if (prefix_para_len > 0)
		memcpy(para_utf32, layout->text + para_start, (size_t)prefix_para_len * sizeof(uint32_t));
	if (rep_cp_count > 0) {
		const int32_t decoded = skb_utf8_to_utf32(replacement, replacement_count, para_utf32 + prefix_para_len, rep_cp_count);
		if (decoded != rep_cp_count) {
			SKB_TEMP_FREE(temp_alloc, para_utf32);
			return NULL;
		}
		for (int32_t i = 0; i < rep_cp_count; ++i) {
			if (skb__is_unsupported_para_break(para_utf32[prefix_para_len + i])) {
				SKB_TEMP_FREE(temp_alloc, para_utf32);
				return NULL;
			}
		}
	}
	const int32_t suffix_para_len = para_end - end;
	if (suffix_para_len > 0)
		memcpy(para_utf32 + prefix_para_len + rep_cp_count, layout->text + end, (size_t)suffix_para_len * sizeof(uint32_t));

	const skb_attribute_set_t content_attrs = {
		.attributes = content->attributes_range.end > content->attributes_range.start
			? layout->attributes + content->attributes_range.start : NULL,
		.attributes_count = content->attributes_range.end - content->attributes_range.start,
	};
	const skb_content_run_t para_content_run = skb_content_run_make_utf32(para_utf32, new_para_len, content_attrs, content->content_id);
	skb_layout_t* edited_para = skb_layout_create_from_runs(temp_alloc, &layout->params, &para_content_run, 1);
	SKB_TEMP_FREE(temp_alloc, para_utf32);

	if (!edited_para || edited_para->flags != 0 || edited_para->decorations_count != 0 ||
		edited_para->text_count != new_para_len || edited_para->shaping_runs_count <= 0 ||
		edited_para->lines_count <= 0 || edited_para->content_runs_count != 1 ||
		edited_para->resolved_direction != layout->resolved_direction ||
		edited_para->content_runs[0].attributes_range.start != content->attributes_range.start ||
		edited_para->content_runs[0].attributes_range.end != content->attributes_range.end) {
		skb_layout_destroy(edited_para);
		return NULL;
	}
	if (keep_shape && (!edited_para->shaped_glyphs ||
		edited_para->shaped_glyphs_count != edited_para->glyphs_count ||
		edited_para->shaped_clusters_count != edited_para->clusters_count)) {
		skb_layout_destroy(edited_para);
		return NULL;
	}

	// Verify cross-paragraph script inheritance (skb__itemize resolves COMMON/INHERITED across '\n')
	// and tab allow-line-break flags (skb__update_text_props sets ALLOW_LINE_BREAK on the char before '\t').
	if (para_start > 0) {
		if (skb__is_implicit_script(edited_para->text[0]) &&
			edited_para->text_props[0].script != layout->text_props[para_start - 1].script) {
			skb_layout_destroy(edited_para);
			return NULL;
		}
		if ((edited_para->text[0] == SKB_CHAR_HORIZONTAL_TAB) != (layout->text[para_start] == SKB_CHAR_HORIZONTAL_TAB)) {
			skb_layout_destroy(edited_para);
			return NULL;
		}
	} else if (para_end < layout->text_count &&
		skb__is_implicit_script(edited_para->text[0]) &&
		edited_para->text_props[edited_para->text_count - 1].script != layout->text_props[para_end].script) {
		bool all_implicit = true;
		for (int32_t i = 0; i < edited_para->text_count; ++i) {
			if (!skb__is_implicit_script(edited_para->text[i])) {
				all_implicit = false;
				break;
			}
		}
		if (all_implicit) {
			skb_layout_destroy(edited_para);
			return NULL;
		}
	}
	if (para_end < layout->text_count) {
		if (edited_para->text_props[edited_para->text_count - 1].script != layout->text_props[para_end - 1].script &&
			skb__is_implicit_script(layout->text[para_end])) {
			skb_layout_destroy(edited_para);
			return NULL;
		}
		if (layout->text[para_end] == SKB_CHAR_HORIZONTAL_TAB) {
			skb_layout_destroy(edited_para);
			return NULL;
		}
	}

	// When there is a suffix paragraph after para_end, edited_para ends with '\n' so
	// skb__layout_lines appends an extra empty trailing line to edited_para that does not exist
	// between paragraphs in the full document.
	int32_t edited_lines_count = edited_para->lines_count;
	if (para_end < layout->text_count) {
		if (edited_lines_count < 2) {
			skb_layout_destroy(edited_para);
			return NULL;
		}
		const skb_layout_line_t* trailing_empty = &edited_para->lines[edited_lines_count - 1];
		if (trailing_empty->text_range.start != edited_para->text_count ||
			trailing_empty->text_range.end != edited_para->text_count ||
			trailing_empty->layout_run_range.start != trailing_empty->layout_run_range.end) {
			skb_layout_destroy(edited_para);
			return NULL;
		}
		edited_lines_count -= 1;
	}
	// A final paragraph ending in '\n' ends with the document's empty last line, which has no runs, as in a full layout.
	int32_t edited_last_run_line = edited_lines_count - 1;
	if (para_end == layout->text_count && edited_last_run_line > 0 &&
		skb_range_is_empty(edited_para->lines[edited_last_run_line].layout_run_range))
		--edited_last_run_line;
	if (edited_para->lines[edited_last_run_line].layout_run_range.end != edited_para->layout_runs_count) {
		skb_layout_destroy(edited_para);
		return NULL;
	}

	skb_layout_t* next = skb_layout_create(&layout->params);
	const int32_t layout_attribute_count = next->attributes_count;
	if (layout_attribute_count > layout->attributes_count ||
		layout_attribute_count != layout->params.layout_attributes.attributes_count) {
		skb_layout_destroy(next);
		skb_layout_destroy(edited_para);
		return NULL;
	}
	if (layout->attributes_count > layout_attribute_count) {
		SKB_ARRAY_RESERVE(next->attributes, layout->attributes_count);
		memcpy(next->attributes + layout_attribute_count,
			layout->attributes + layout_attribute_count,
			(size_t)(layout->attributes_count - layout_attribute_count) * sizeof(skb_attribute_t));
	}
	next->attributes_count = layout->attributes_count;
	next->params.layout_attributes.attributes = next->attributes;

	// Content run
	SKB_ARRAY_RESERVE(next->content_runs, 1);
	next->content_runs[0] = *content;
	next->content_runs[0].text_range.end = new_text_count;
	next->content_runs_count = 1;
	next->resolved_direction = layout->resolved_direction;
	next->padding = layout->padding;
	next->flags = 0;

	// Splice text & text_props
	skb__reserve_text(next, new_text_count);
	const int32_t suffix_text_count = layout->text_count - para_end;
	if (para_start > 0) {
		memcpy(next->text, layout->text, (size_t)para_start * sizeof(*next->text));
		memcpy(next->text_props, layout->text_props, (size_t)para_start * sizeof(*next->text_props));
	}
	memcpy(next->text + para_start, edited_para->text, (size_t)new_para_len * sizeof(*next->text));
	memcpy(next->text_props + para_start, edited_para->text_props, (size_t)new_para_len * sizeof(*next->text_props));
	if (suffix_text_count > 0) {
		memcpy(next->text + para_start + new_para_len, layout->text + para_end, (size_t)suffix_text_count * sizeof(*next->text));
		memcpy(next->text_props + para_start + new_para_len, layout->text_props + para_end, (size_t)suffix_text_count * sizeof(*next->text_props));
	}
	next->text_count = new_text_count;

	// Compute array deltas
	const int32_t glyph_delta = edited_para->glyphs_count - (old_glyph_end - old_glyph_start);
	const int32_t cluster_delta = edited_para->clusters_count - (old_cluster_end - old_cluster_start);
	const int32_t lrun_delta = edited_para->layout_runs_count - (old_lrun_end - old_lrun_start);

	// Splice shaping_runs
	const int32_t new_sruns_count = layout->shaping_runs_count + edited_para->shaping_runs_count - (last_srun - first_srun);
	SKB_ARRAY_RESERVE(next->shaping_runs, new_sruns_count);
	if (first_srun > 0)
		memcpy(next->shaping_runs, layout->shaping_runs, (size_t)first_srun * sizeof(*next->shaping_runs));
	for (int32_t i = 0; i < edited_para->shaping_runs_count; ++i) {
		skb__shaping_run_t sr = edited_para->shaping_runs[i];
		sr.text_range.start += para_start;
		sr.text_range.end += para_start;
		sr.glyph_range.start += old_glyph_start;
		sr.glyph_range.end += old_glyph_start;
		sr.cluster_range.start += old_cluster_start;
		sr.cluster_range.end += old_cluster_start;
		next->shaping_runs[first_srun + i] = sr;
	}
	const int32_t suffix_sruns_dst = first_srun + edited_para->shaping_runs_count;
	for (int32_t i = last_srun; i < layout->shaping_runs_count; ++i) {
		skb__shaping_run_t sr = layout->shaping_runs[i];
		sr.text_range.start += text_delta;
		sr.text_range.end += text_delta;
		sr.glyph_range.start += glyph_delta;
		sr.glyph_range.end += glyph_delta;
		sr.cluster_range.start += cluster_delta;
		sr.cluster_range.end += cluster_delta;
		next->shaping_runs[suffix_sruns_dst + (i - last_srun)] = sr;
	}
	next->shaping_runs_count = new_sruns_count;

	// Splice clusters
	const int32_t new_clusters_count = layout->clusters_count + cluster_delta;
	SKB_ARRAY_RESERVE(next->clusters, new_clusters_count);
	if (old_cluster_start > 0)
		memcpy(next->clusters, layout->clusters, (size_t)old_cluster_start * sizeof(*next->clusters));
	for (int32_t i = 0; i < edited_para->clusters_count; ++i) {
		skb_cluster_t c = edited_para->clusters[i];
		c.text_offset += para_start;
		c.glyphs_offset += old_glyph_start;
		next->clusters[old_cluster_start + i] = c;
	}
	const int32_t suffix_clusters_dst = old_cluster_start + edited_para->clusters_count;
	for (int32_t i = old_cluster_end; i < layout->clusters_count; ++i) {
		skb_cluster_t c = layout->clusters[i];
		c.text_offset += text_delta;
		c.glyphs_offset += glyph_delta;
		next->clusters[suffix_clusters_dst + (i - old_cluster_end)] = c;
	}
	next->clusters_count = new_clusters_count;

	// Splice glyphs
	const int32_t new_glyphs_count = layout->glyphs_count + glyph_delta;
	SKB_ARRAY_RESERVE(next->glyphs, new_glyphs_count);
	if (old_glyph_start > 0)
		memcpy(next->glyphs, layout->glyphs, (size_t)old_glyph_start * sizeof(*next->glyphs));
	for (int32_t i = 0; i < edited_para->glyphs_count; ++i) {
		skb_glyph_t g = edited_para->glyphs[i];
		g.cluster_idx += old_cluster_start;
		next->glyphs[old_glyph_start + i] = g;
	}
	const int32_t suffix_glyphs_dst = old_glyph_start + edited_para->glyphs_count;
	const int32_t suffix_glyphs_count = layout->glyphs_count - old_glyph_end;
	if (suffix_glyphs_count > 0) {
		if (cluster_delta == 0) {
			memcpy(next->glyphs + suffix_glyphs_dst, layout->glyphs + old_glyph_end,
				(size_t)suffix_glyphs_count * sizeof(*next->glyphs));
		} else {
			for (int32_t i = 0; i < suffix_glyphs_count; ++i) {
				skb_glyph_t g = layout->glyphs[old_glyph_end + i];
				g.cluster_idx += cluster_delta;
				next->glyphs[suffix_glyphs_dst + i] = g;
			}
		}
	}
	next->glyphs_count = new_glyphs_count;

	// Splice shaped_glyphs when SKB_LAYOUT_PARAMS_KEEP_SHAPE is enabled
	if (keep_shape) {
		SKB_ARRAY_RESERVE(next->shaped_glyphs, new_glyphs_count);
		if (old_glyph_start > 0)
			memcpy(next->shaped_glyphs, layout->shaped_glyphs, (size_t)old_glyph_start * sizeof(*next->shaped_glyphs));
		for (int32_t i = 0; i < edited_para->shaped_glyphs_count; ++i) {
			skb_glyph_t g = edited_para->shaped_glyphs[i];
			g.cluster_idx += old_cluster_start;
			next->shaped_glyphs[old_glyph_start + i] = g;
		}
		if (suffix_glyphs_count > 0) {
			if (cluster_delta == 0) {
				memcpy(next->shaped_glyphs + suffix_glyphs_dst, layout->shaped_glyphs + old_glyph_end,
					(size_t)suffix_glyphs_count * sizeof(*next->shaped_glyphs));
			} else {
				for (int32_t i = 0; i < suffix_glyphs_count; ++i) {
					skb_glyph_t g = layout->shaped_glyphs[old_glyph_end + i];
					g.cluster_idx += cluster_delta;
					next->shaped_glyphs[suffix_glyphs_dst + i] = g;
				}
			}
		}
		next->shaped_glyphs_count = new_glyphs_count;
		next->shaped_clusters_count = new_clusters_count;
	}

	// Splice layout_runs
	const int32_t new_lruns_count = layout->layout_runs_count + lrun_delta;
	SKB_ARRAY_RESERVE(next->layout_runs, new_lruns_count);
	if (old_lrun_start > 0)
		memcpy(next->layout_runs, layout->layout_runs, (size_t)old_lrun_start * sizeof(*next->layout_runs));
	for (int32_t i = 0; i < edited_para->layout_runs_count; ++i) {
		skb_layout_run_t lr = edited_para->layout_runs[i];
		lr.type = content->type;
		lr.glyph_range.start += old_glyph_start;
		lr.glyph_range.end += old_glyph_start;
		lr.cluster_range.start += old_cluster_start;
		lr.cluster_range.end += old_cluster_start;
		next->layout_runs[old_lrun_start + i] = lr;
	}
	const int32_t suffix_lruns_dst = old_lrun_start + edited_para->layout_runs_count;
	for (int32_t i = old_lrun_end; i < layout->layout_runs_count; ++i) {
		skb_layout_run_t lr = layout->layout_runs[i];
		lr.glyph_range.start += glyph_delta;
		lr.glyph_range.end += glyph_delta;
		lr.cluster_range.start += cluster_delta;
		lr.cluster_range.end += cluster_delta;
		next->layout_runs[suffix_lruns_dst + (i - old_lrun_end)] = lr;
	}
	next->layout_runs_count = new_lruns_count;

	// Splice lines and adjust Y positions / baselines / glyph offset_y where needed
	const int32_t new_lines_count = layout->lines_count + edited_lines_count - (last_line - first_line);
	SKB_ARRAY_RESERVE(next->lines, new_lines_count);
	if (first_line > 0)
		memcpy(next->lines, layout->lines, (size_t)first_line * sizeof(*next->lines));

	float cur_y = layout->lines[first_line].bounds.y;
	for (int32_t i = 0; i < edited_lines_count; ++i) {
		skb_layout_line_t line = edited_para->lines[i];
		line.text_range.start += para_start;
		line.text_range.end += para_start;
		line.last_grapheme_offset += para_start;
		// An empty line (the document's last) has no runs; a full layout gives it an empty range at 0.
		if (!skb_range_is_empty(line.layout_run_range)) {
			line.layout_run_range.start += old_lrun_start;
			line.layout_run_range.end += old_lrun_start;
		}

		const float old_baseline = line.baseline;
		line.bounds.y = cur_y;
		const float leading = line.bounds.height - (-line.ascender + line.descender);
		line.baseline = line.bounds.y + leading * 0.5f - line.ascender;
		const float baseline_delta = line.baseline - old_baseline;

		if (baseline_delta != 0.f) {
			if (line.layout_run_range.start != line.layout_run_range.end &&
				line.culling_bounds.width >= 0.f && line.culling_bounds.height >= 0.f)
				line.culling_bounds.y += baseline_delta;
			for (int32_t ri = line.layout_run_range.start; ri < line.layout_run_range.end; ++ri) {
				skb_layout_run_t* lr = &next->layout_runs[ri];
				lr->bounds.y += baseline_delta;
				lr->ref_baseline += baseline_delta;
				for (int32_t gi = lr->glyph_range.start; gi < lr->glyph_range.end; ++gi)
					next->glyphs[gi].offset_y += baseline_delta;
			}
		}

		cur_y += line.bounds.height;
		next->lines[first_line + i] = line;
	}

	const int32_t suffix_lines_dst = first_line + edited_lines_count;
	const bool suffix_y_shifted = (last_line < layout->lines_count) && (cur_y != layout->lines[last_line].bounds.y);
	for (int32_t i = last_line; i < layout->lines_count; ++i) {
		skb_layout_line_t line = layout->lines[i];
		line.text_range.start += text_delta;
		line.text_range.end += text_delta;
		line.last_grapheme_offset += text_delta;
		if (!skb_range_is_empty(line.layout_run_range)) {
			line.layout_run_range.start += lrun_delta;
			line.layout_run_range.end += lrun_delta;
		}

		if (suffix_y_shifted) {
			const float old_baseline = line.baseline;
			line.bounds.y = cur_y;
			const float leading = line.bounds.height - (-line.ascender + line.descender);
			line.baseline = line.bounds.y + leading * 0.5f - line.ascender;
			const float baseline_delta = line.baseline - old_baseline;

			if (baseline_delta != 0.f) {
				if (line.layout_run_range.start != line.layout_run_range.end &&
					line.culling_bounds.width >= 0.f && line.culling_bounds.height >= 0.f)
					line.culling_bounds.y += baseline_delta;
				for (int32_t ri = line.layout_run_range.start; ri < line.layout_run_range.end; ++ri) {
					skb_layout_run_t* lr = &next->layout_runs[ri];
					lr->bounds.y += baseline_delta;
					lr->ref_baseline += baseline_delta;
					for (int32_t gi = lr->glyph_range.start; gi < lr->glyph_range.end; ++gi)
						next->glyphs[gi].offset_y += baseline_delta;
				}
			}
			cur_y += line.bounds.height;
		}

		next->lines[suffix_lines_dst + (i - last_line)] = line;
	}
	next->lines_count = new_lines_count;

	// Recompute layout->bounds and layout->advance_y identically to skb__layout_lines
	const skb_text_wrap_t text_wrap = has_width_constraint
		? skb_attributes_get_text_wrap(layout_attrs, attr_collection)
		: SKB_WRAP_NONE;
	const float inner_layout_width = has_width_constraint
		? skb_maxf(0.f, layout->params.layout_width - (next->padding.left + next->padding.right))
		: 0.f;

	float calculated_width = 0.f;
	float calculated_height = 0.f;
	for (int32_t li = 0; li < next->lines_count; ++li) {
		const skb_layout_line_t* line = &next->lines[li];
		calculated_height += line->bounds.height;
		if (text_wrap == SKB_WRAP_NONE) {
			float line_w = line->bounds.width;
			if (li == 0)
				line_w = skb_maxf(0.f, line_w - line->padding_left - line->padding_right);
			calculated_width = skb_maxf(calculated_width, line_w);
		}
	}
	if (text_wrap != SKB_WRAP_NONE)
		calculated_width = inner_layout_width;

	const float container_width = has_width_constraint ? inner_layout_width : calculated_width;
	const float content_x = skb_calc_align_offset(
		resolved_h_align, calculated_width, container_width) + next->padding.left;

	next->advance_y = next->padding.top + calculated_height + next->padding.bottom;
	next->bounds.x = content_x - next->padding.left;
	next->bounds.y = 0.f;
	next->bounds.width = calculated_width + next->padding.left + next->padding.right;
	next->bounds.height = calculated_height + next->padding.top + next->padding.bottom;

	next->reflow_measured_clusters = edited_para->reflow_measured_clusters;
	next->reused_prefix_rows = first_line;
	next->reflowed_rows = edited_lines_count;
	next->reused_suffix_rows = layout->lines_count - last_line;

	skb__retain_flat_shape(next);
	next->generation = layout->generation == UINT64_MAX ? 1 : layout->generation + 1;

	skb_layout_destroy(edited_para);
	return next;
}

skb_layout_t* skb_layout_create_ascii_edit(const skb_layout_t* layout, skb_temp_alloc_t* temp_alloc,
	int32_t start, int32_t end, const char* replacement, int32_t replacement_count)
{
	if (!layout || !temp_alloc || (!replacement && replacement_count != 0) || start < 0 || end < start ||
		end > layout->text_count)
		return NULL;
	if (replacement_count < 0) {
		if (!replacement)
			return NULL;
		replacement_count = (int32_t)strlen(replacement);
	}
	if (replacement_count < 0)
		return NULL;

	if (!skb__one_ascii_glyph_per_codepoint(layout))
		return skb__try_multiline_paragraph_edit(layout, temp_alloc, start, end, replacement, replacement_count);

	if (replacement_count > 8 || layout->text_count > INT32_MAX - replacement_count)
		return NULL;
	for (int32_t i = 0; i < replacement_count; ++i) {
		const unsigned char c = (unsigned char)replacement[i];
		if (c < 0x20 || c > 0x7e)
			return NULL;
	}

	const int32_t context_start = start > 16 ? start - 16 : 0;
	const int32_t context_end = end <= layout->text_count - 16 ? end + 16 : layout->text_count;
	const int32_t delta = replacement_count - (end - start);
	const int32_t window_count = context_end - context_start + delta;
	const int32_t new_count = layout->text_count + delta;
	if (window_count <= 0 || new_count <= 0)
		return NULL;
	uint32_t* window_text = skb_malloc((size_t)window_count * sizeof(uint32_t));
	for (int32_t i = context_start; i < start; ++i)
		window_text[i - context_start] = skb__layout_text_at(layout, i);
	for (int32_t i = 0; i < replacement_count; ++i)
		window_text[start - context_start + i] = (uint8_t)replacement[i];
	for (int32_t i = end; i < context_end; ++i)
		window_text[i - context_start + delta] = skb__layout_text_at(layout, i);

	const skb__content_run_t* content = &layout->content_runs[0];
	const skb_attribute_set_t text_attributes = {
		.attributes = content->attributes_range.end > content->attributes_range.start
			? layout->attributes + content->attributes_range.start : NULL,
		.attributes_count = content->attributes_range.end - content->attributes_range.start,
	};
	skb_layout_t* window = skb_layout_create_utf32(temp_alloc, &layout->params,
		window_text, window_count, text_attributes);
	skb_free(window_text);
	if (!window || !skb__one_ascii_glyph_per_codepoint(window) ||
		window->shaping_runs[0].font_handle != layout->shaping_runs[0].font_handle ||
		window->shaping_runs[0].font_size != layout->shaping_runs[0].font_size ||
		window->shaping_runs[0].script != layout->shaping_runs[0].script) {
		skb_layout_destroy(window);
		return NULL;
	}
	// The local end is an artificial end of input when unchanged text follows.
	if (context_end < layout->text_count)
		window->text_props[window_count - 1] = skb__layout_text_property_at(layout, context_end - 1);
	const int32_t left_guard = start - context_start < 4 ? start - context_start : 4;
	const int32_t right_guard = context_end - end < 4 ? context_end - end : 4;
	for (int32_t i = 0; i < left_guard; ++i)
		if (!skb__same_ascii_seam(layout, context_start + i, window, i)) {
			skb_layout_destroy(window);
			return NULL;
		}
	for (int32_t i = 0; i < right_guard; ++i) {
		const int32_t old_index = context_end - right_guard + i;
		const int32_t window_index = window_count - right_guard + i;
		if (!skb__same_ascii_seam(layout, old_index, window, window_index)) {
			skb_layout_destroy(window);
			return NULL;
		}
	}

	skb_layout_t* next = skb_layout_create(&layout->params);
	const int32_t layout_attribute_count = next->attributes_count;
	if (layout_attribute_count > layout->attributes_count ||
		layout_attribute_count != layout->params.layout_attributes.attributes_count) {
		skb_layout_destroy(next);
		skb_layout_destroy(window);
		return NULL;
	}
	if (layout->attributes_count > layout_attribute_count) {
		SKB_ARRAY_RESERVE(next->attributes, layout->attributes_count);
		memcpy(next->attributes + layout_attribute_count,
			layout->attributes + layout_attribute_count,
			(size_t)(layout->attributes_count - layout_attribute_count) * sizeof(skb_attribute_t));
	}
	next->attributes_count = layout->attributes_count;
	next->params.layout_attributes.attributes = next->attributes;

	SKB_ARRAY_RESERVE(next->content_runs, 1);
	next->content_runs[0] = layout->content_runs[0];
	next->content_runs[0].text_range.end = new_count;
	next->content_runs_count = 1;
	SKB_ARRAY_RESERVE(next->shaping_runs, 1);
	next->shaping_runs[0] = layout->shaping_runs[0];
	next->shaping_runs[0].text_range.end = new_count;
	next->shaping_runs[0].glyph_range.end = new_count;
	next->shaping_runs[0].cluster_range.end = new_count;
	next->shaping_runs_count = 1;
	next->resolved_direction = layout->resolved_direction;
	next->text_count = next->clusters_count = next->glyphs_count = new_count;
	int32_t destination = 0;
	skb__append_shape_range(next, layout, 0, context_start, &destination);
	skb__append_shape_range(next, window, 0, window_count, &destination);
	skb__append_shape_range(next, layout, context_end, layout->text_count, &destination);
	assert(destination == new_count);
	next->shape_cache = skb_malloc(sizeof(*next->shape_cache));
	SKB_ZERO_STRUCT(next->shape_cache);
	skb__layout_build_context_t build_context = {0};
	build_context.temp_alloc = temp_alloc;
	build_context.reusable_culling_layout = layout;
	build_context.culling_edit_start = context_start;
	build_context.culling_edit_end = context_end;
	build_context.edit_delta = delta;
	const bool can_index = skb__can_index_ascii_rows(layout) && skb__can_index_ascii_rows(window);
	const skb_text_overflow_t overflow = skb_attributes_get_text_overflow(
		layout->params.layout_attributes, layout->params.attribute_collection);
	const bool indexed_reflow = can_index &&
		((layout->params.flags & SKB_LAYOUT_PARAMS_IGNORE_OVERFLOW) ||
		 overflow == SKB_OVERFLOW_NONE || overflow == SKB_OVERFLOW_SCROLL);
	const skb_attribute_paragraph_padding_t paragraph_padding = skb_attributes_get_paragraph_padding(
		layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_attribute_indent_increment_t indent = skb_attributes_get_indent_increment(
		layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_align_t align = skb_attributes_get_horizontal_align(
		layout->params.layout_attributes, layout->params.attribute_collection);
	const bool no_line_breaks = layout->ascii_no_line_breaks && window->ascii_no_line_breaks;
	build_context.incremental_rows = indexed_reflow && no_line_breaks && layout->params.layout_width > 0.f &&
		skb_attributes_get_text_wrap(layout->params.layout_attributes, layout->params.attribute_collection) == SKB_WRAP_WORD_CHAR &&
		(align == SKB_ALIGN_START || align == SKB_ALIGN_LEFT) &&
		paragraph_padding.start == 0.f && paragraph_padding.end == 0.f &&
		indent.first_line_increment == 0.f && indent.level_increment == 0.f &&
		skb_attributes_get_indent_level(layout->params.layout_attributes, layout->params.attribute_collection) == 0;
	if (build_context.incremental_rows) {
		const skb_layout_line_t first_line_value = skb_layout_get_line_at(layout, 0);
		const skb_layout_line_t* first_line = &first_line_value;
		const skb_layout_run_t first_run_value = skb_layout_get_layout_run_at(layout, 0);
		const skb_layout_run_t* first_run = &first_run_value;
		const skb_font_t* font = skb_font_collection_get_font(layout->params.font_collection, first_run->font_handle);
		const float ascender = font->metrics.ascender * first_run->font_size;
		const float descender = font->metrics.descender * first_run->font_size;
		build_context.incremental_rows = ascender <= 0.f && descender >= 0.f &&
			skb_attributes_get_baseline_align(layout->params.layout_attributes, layout->params.attribute_collection) == SKB_BASELINE_ALPHABETIC &&
			first_run->padding.top == 0.f && first_run->padding.bottom == 0.f &&
			first_line->ascender == ascender && first_line->descender == descender;
	}
	const skb_layout_line_t source_first_line = skb_layout_get_line_at(layout, 0);
	const bool same_metrics = window->lines[0].bounds.height == source_first_line.bounds.height &&
		window->lines[0].ascender == source_first_line.ascender && window->lines[0].descender == source_first_line.descender;
	build_context.incremental_rows = build_context.incremental_rows && same_metrics;
	const bool reused_lines = can_index && same_metrics && (delta == 0
		? skb__reuse_ascii_line_geometry(next, layout, window, context_start)
		: (!build_context.incremental_rows && skb__reuse_ascii_rows_with_stable_breaks(next, layout, window, delta)));
	if (!reused_lines && indexed_reflow) {
		// Immutable shape data supplies advances; finalized rows own positions.
		skb__layout_lines(&build_context, next);
	} else if (!reused_lines) {
		skb__materialize_shape_for_reflow(next, false);
		// Full reflow expects shaping-local origins. Successful geometry reuse
		// overwrites changed origins itself and needs no preparatory clear pass.
		for (int32_t i = 0; i < new_count; ++i) {
			next->glyphs[i].offset_x = 0.f;
			next->glyphs[i].offset_y = 0.f;
		}
		skb__layout_lines(&build_context, next);
		skb__retain_flat_shape(next);
	}
	if (next->shape_pieces_count) {
		// The source and local window are checked; indexed construction preserves their invariants.
		next->ascii_shape_valid = true;
		next->ascii_rows_valid = true;
		next->ascii_no_line_breaks = no_line_breaks;
	}
	skb__retain_flat_rows(next);
	next->generation = layout->generation == UINT64_MAX ? 1 : layout->generation + 1;
	skb_layout_destroy(window);

	return next;
}

bool skb_layout_try_edit_ascii(skb_layout_t* layout, skb_temp_alloc_t* temp_alloc,
	int32_t start, int32_t end, const char* replacement, int32_t replacement_count)
{
	skb_layout_t* next = skb_layout_create_ascii_edit(layout, temp_alloc,
		start, end, replacement, replacement_count);
	if (!next)
		return false;
	skb_layout_t previous = *layout;
	*layout = *next;
	skb_free(next);
	previous.should_free_instance = false;
	skb_layout_destroy(&previous);
	return true;
}

void skb_layout_destroy(skb_layout_t* layout)
{
	if (!layout) return;
	skb__detach_shape(layout, false);
	skb__detach_rows(layout, false);

	skb_free(layout->attributes);
	skb_free(layout->content_runs);
	skb_free(layout->shaping_runs);
	skb_free(layout->layout_runs);
	skb_free(layout->decorations);
	skb_free(layout->lines);
	skb_free(layout->shaped_glyphs);

	bool should_free_instance = layout->should_free_instance;
	SKB_ZERO_STRUCT(layout);

	if (should_free_instance)
		skb_free(layout);
}

skb_layout_t* skb_layout_create_reflowed(const skb_layout_t* source, skb_temp_alloc_t* temp_alloc,
	const skb_layout_params_t* params)
{
	// An edited layout keeps its shape in pieces, and its kept glyphs are no longer its content's.
	if (!source || !temp_alloc || !params || !source->shaped_glyphs || source->shape_pieces_count ||
		source->shaped_glyphs_count <= 0 || source->shaped_clusters_count > source->clusters_count)
		return NULL;

	skb_layout_t* next = skb_layout_create(params);
	next->params.flags |= SKB_LAYOUT_PARAMS_KEEP_SHAPE;

	// The content runs' attributes follow the layout's own in the attribute array, in both layouts.
	const int32_t source_layout_count = source->params.layout_attributes.attributes_count;
	const int32_t next_layout_count = next->attributes_count;
	const int32_t content_count = source->attributes_count - source_layout_count;
	if (content_count > 0) {
		SKB_ARRAY_RESERVE(next->attributes, next_layout_count + content_count);
		memcpy(next->attributes + next_layout_count, source->attributes + source_layout_count,
			(size_t)content_count * sizeof(skb_attribute_t));
		next->attributes_count += content_count;
	}
	next->params.layout_attributes.attributes = next->attributes;
	next->params.layout_attributes.attributes_count = next_layout_count;

	SKB_ARRAY_RESERVE(next->content_runs, source->content_runs_count);
	for (int32_t i = 0; i < source->content_runs_count; ++i) {
		skb__content_run_t run = source->content_runs[i];
		if (!skb_range_is_empty(run.attributes_range)) {
			run.attributes_range.start += next_layout_count - source_layout_count;
			run.attributes_range.end += next_layout_count - source_layout_count;
		}
		next->content_runs[i] = run;
	}
	next->content_runs_count = source->content_runs_count;

	skb__reserve_text(next, source->text_count);
	memcpy(next->text, source->text, (size_t)source->text_count * sizeof(*next->text));
	memcpy(next->text_props, source->text_props, (size_t)source->text_count * sizeof(*next->text_props));
	next->text_count = source->text_count;

	SKB_ARRAY_RESERVE(next->shaping_runs, source->shaping_runs_count);
	memcpy(next->shaping_runs, source->shaping_runs, (size_t)source->shaping_runs_count * sizeof(skb__shaping_run_t));
	next->shaping_runs_count = source->shaping_runs_count;

	SKB_ARRAY_RESERVE(next->glyphs, source->shaped_glyphs_count);
	memcpy(next->glyphs, source->shaped_glyphs, (size_t)source->shaped_glyphs_count * sizeof(skb_glyph_t));
	next->glyphs_count = source->shaped_glyphs_count;
	SKB_ARRAY_RESERVE(next->clusters, source->shaped_clusters_count);
	memcpy(next->clusters, source->clusters, (size_t)source->shaped_clusters_count * sizeof(skb_cluster_t));
	next->clusters_count = source->shaped_clusters_count;

	SKB_ARRAY_RESERVE(next->shaped_glyphs, source->shaped_glyphs_count);
	memcpy(next->shaped_glyphs, source->shaped_glyphs, (size_t)source->shaped_glyphs_count * sizeof(skb_glyph_t));
	next->shaped_glyphs_count = source->shaped_glyphs_count;
	next->shaped_clusters_count = source->shaped_clusters_count;
	next->resolved_direction = source->resolved_direction;

	skb__layout_build_context_t build_context = {0};
	build_context.temp_alloc = temp_alloc;
	skb__layout_lines(&build_context, next);
	skb__retain_flat_shape(next);
	return next;
}

const skb_layout_params_t* skb_layout_get_params(const skb_layout_t* layout)
{
	assert(layout);
	return &layout->params;
}

uint64_t skb_layout_get_generation(const skb_layout_t* layout)
{
	assert(layout);
	return layout->generation;
}

int32_t skb_layout_get_text_count(const skb_layout_t* layout)
{
	assert(layout);
	return layout->text_count;
}

const uint32_t* skb_layout_get_text(const skb_layout_t* layout)
{
	assert(layout);
	if (!layout->shape_pieces_count) return layout->text;
	if (!layout->shape_cache->text) {
		layout->shape_cache->text = skb_malloc((size_t)layout->text_count * sizeof(uint32_t));
		for (int32_t i = 0; i < layout->text_count; ++i)
			layout->shape_cache->text[i] = skb__layout_text_at(layout, i);
	}
	return layout->shape_cache->text;
}

const skb_text_property_t* skb_layout_get_text_properties(const skb_layout_t* layout)
{
	assert(layout);
	if (!layout->shape_pieces_count) return layout->text_props;
	if (!layout->shape_cache->properties) {
		layout->shape_cache->properties = skb_malloc((size_t)layout->text_count * sizeof(skb_text_property_t));
		for (int32_t i = 0; i < layout->text_count; ++i)
			layout->shape_cache->properties[i] = skb__layout_text_property_at(layout, i);
	}
	return layout->shape_cache->properties;
}

uint32_t skb_layout_get_text_at(const skb_layout_t* layout, int32_t index)
{
	return skb__layout_text_at(layout, index);
}

skb_text_property_t skb_layout_get_text_property_at(const skb_layout_t* layout, int32_t index)
{
	return skb__layout_text_property_at(layout, index);
}

skb_glyph_t skb_layout_get_glyph_at(const skb_layout_t* layout, int32_t index)
{
	return skb__layout_glyph_at(layout, index);
}

skb_cluster_t skb_layout_get_cluster_at(const skb_layout_t* layout, int32_t index)
{
	return skb__layout_cluster_at(layout, index);
}

int32_t skb_layout_get_layout_runs_count(const skb_layout_t* layout)
{
	assert(layout);
	return layout->layout_runs_count;
}

const skb_layout_run_t* skb_layout_get_layout_runs(const skb_layout_t* layout)
{
	assert(layout);
	if (!layout->row_pieces_count) return layout->layout_runs;
	if (!layout->row_cache->runs) {
		layout->row_cache->runs = skb_malloc((size_t)layout->layout_runs_count * sizeof(*layout->row_cache->runs));
		for (int32_t i = 0; i < layout->layout_runs_count; ++i)
			layout->row_cache->runs[i] = skb_layout_get_layout_run_at(layout, i);
	}
	return layout->row_cache->runs;
}

skb_layout_run_t skb_layout_get_layout_run_at(const skb_layout_t* layout, int32_t index)
{
	assert(layout && index >= 0 && index < layout->layout_runs_count);
	if (!layout->row_pieces_count) return layout->layout_runs[index];
	const skb__row_piece_t* piece = skb__row_piece_at(layout, index);
	skb_layout_run_t run = piece->block->runs[piece->source_start + index - piece->destination_start];
	run.glyph_range.start += piece->text_delta; run.glyph_range.end += piece->text_delta;
	run.cluster_range.start += piece->text_delta; run.cluster_range.end += piece->text_delta;
	return run;
}

int32_t skb_layout_get_glyphs_count(const skb_layout_t* layout)
{
	assert(layout);
	return layout->glyphs_count;
}

const skb_glyph_t* skb_layout_get_glyphs(const skb_layout_t* layout)
{
	assert(layout);
	if (!layout->shape_pieces_count) return layout->glyphs;
	if (!layout->shape_cache->glyphs) {
		skb_glyph_t* glyphs = skb_malloc((size_t)layout->glyphs_count * sizeof(*glyphs));
		for (int32_t row = 0; row < layout->lines_count; ++row) {
			const skb_layout_line_t line_value = skb_layout_get_line_at(layout, row);
			const skb_layout_line_t* line = &line_value;
			float x = line->bounds.x;
			for (int32_t i = line->text_range.start; i < line->text_range.end; ++i) {
				glyphs[i] = skb__layout_shape_glyph_at(layout, i);
				glyphs[i].offset_x = x;
				glyphs[i].offset_y = line->baseline;
				x += glyphs[i].advance_x;
			}
		}
		layout->shape_cache->glyphs = glyphs;
	}
	return layout->shape_cache->glyphs;
}

bool skb_layout_iterate_render_glyphs(const skb_layout_t* layout, skb_layout_render_glyph_func_t* callback, void* context)
{
	assert(layout);
	return skb_layout_iterate_render_glyphs_range(layout, (skb_range_t){0, layout->lines_count}, callback, context);
}

bool skb_layout_iterate_render_glyphs_range(const skb_layout_t* layout, skb_range_t line_range, skb_layout_render_glyph_func_t* callback, void* context)
{
	assert(layout);
	assert(callback);
	if (line_range.start < 0 || line_range.end < line_range.start || line_range.end > layout->lines_count)
		return false;

	for (int32_t line_idx = line_range.start; line_idx < line_range.end; line_idx++) {
		const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
		const skb_layout_line_t* line = &line_value;
		for (int32_t run_idx = line->layout_run_range.start; run_idx < line->layout_run_range.end; run_idx++) {
			const skb_layout_run_t run_value = skb_layout_get_layout_run_at(layout, run_idx);
			const skb_layout_run_t* run = &run_value;
			if (run->type != SKB_CONTENT_RUN_UTF8 && run->type != SKB_CONTENT_RUN_UTF32)
				continue;

			const skb_attribute_set_t attributes = skb__get_run_attributes(layout, run->attributes_range);
			const skb_attribute_paint_t paint = skb_attributes_get_paint(
				SKB_PAINT_TEXT, SKB_PAINT_STATE_DEFAULT, attributes, layout->params.attribute_collection);

			float indexed_x = line->bounds.x;
			for (int32_t glyph_idx = run->glyph_range.start; glyph_idx < run->glyph_range.end; glyph_idx++) {
				skb_glyph_t source_value = skb__layout_shape_glyph_at(layout, glyph_idx);
				if (layout->shape_pieces_count) {
					source_value.offset_x = indexed_x;
					source_value.offset_y = line->baseline;
					indexed_x += source_value.advance_x;
				}
				const skb_glyph_t* source = &source_value;
				skb_range_t text_range = {0, 0};
				if (source->cluster_idx >= 0 && source->cluster_idx < layout->clusters_count) {
					const skb_cluster_t cluster_value = skb__layout_cluster_at(layout, source->cluster_idx);
					const skb_cluster_t* cluster = &cluster_value;
					text_range.start = cluster->text_offset;
					text_range.end = cluster->text_offset + cluster->text_count;
				}

				const skb_layout_render_glyph_t render_glyph = {
					.font_handle = run->font_handle,
					.glyph_id = source->gid,
					.offset_x = source->offset_x,
					.offset_y = source->offset_y,
					.advance_x = source->advance_x,
					.font_size = run->font_size,
					.text_range = text_range,
					.color = paint.color,
					.direction = run->direction,
					.script = run->script,
					.bidi_level = run->bidi_level,
					.flags = run->flags,
					.content_id = run->content_id,
				};
				if (!callback(&render_glyph, context))
					return false;
			}
		}
	}

	return true;
}

typedef struct skb__prepare_glyphs_context_t {
	skb_image_atlas_t* atlas;
	skb_font_collection_t* font_collection;
	float pixel_scale;
	skb_rasterize_alpha_mode_t alpha_mode;
	bool valid;
} skb__prepare_glyphs_context_t;

static bool skb__prepare_render_glyph(const skb_layout_render_glyph_t* glyph, void* context)
{
	skb__prepare_glyphs_context_t* prepare = (skb__prepare_glyphs_context_t*)context;
	const skb_quad_t quad = skb_image_atlas_get_glyph_quad(
		prepare->atlas, 0.f, 0.f, prepare->pixel_scale, prepare->font_collection,
		glyph->font_handle, glyph->glyph_id, glyph->font_size, glyph->color, prepare->alpha_mode);
	if (quad.flags & SKB_QUAD_IS_EMPTY)
		return true;

	const int32_t texture_count = skb_image_atlas_get_texture_count(prepare->atlas);
	if (quad.texture_idx >= texture_count || quad.pattern.width <= 0.f || quad.pattern.height <= 0.f) {
		prepare->valid = false;
		return false;
	}
	return true;
}

bool skb_layout_prepare_glyphs(
	const skb_layout_t* layout, skb_image_atlas_t* atlas, skb_temp_alloc_t* temp_alloc,
	skb_rasterizer_t* rasterizer, float pixel_scale, skb_rasterize_alpha_mode_t alpha_mode)
{
	assert(layout);
	return skb_layout_prepare_glyphs_range(layout, (skb_range_t){0, layout->lines_count}, atlas, temp_alloc, rasterizer, pixel_scale, alpha_mode);
}

bool skb_layout_prepare_glyphs_range(
	const skb_layout_t* layout, skb_range_t line_range, skb_image_atlas_t* atlas, skb_temp_alloc_t* temp_alloc,
	skb_rasterizer_t* rasterizer, float pixel_scale, skb_rasterize_alpha_mode_t alpha_mode)
{
	assert(layout);
	assert(atlas);
	assert(temp_alloc);
	assert(rasterizer);
	if (pixel_scale <= 0.f)
		return false;

	skb__prepare_glyphs_context_t prepare = {
		.atlas = atlas,
		.font_collection = layout->params.font_collection,
		.pixel_scale = pixel_scale,
		.alpha_mode = alpha_mode,
		.valid = true,
	};
	if (!skb_layout_iterate_render_glyphs_range(layout, line_range, skb__prepare_render_glyph, &prepare) || !prepare.valid)
		return false;

	// The return value reports whether pixels changed, not whether rasterization
	// was successful. Reaching this point means the preparation completed.
	skb_image_atlas_rasterize_missing_items(atlas, temp_alloc, rasterizer);
	return true;
}

int32_t skb_layout_get_clusters_count(const skb_layout_t* layout)
{
	assert(layout);
	return layout->clusters_count;
}

const skb_cluster_t* skb_layout_get_clusters(const skb_layout_t* layout)
{
	assert(layout);
	if (!layout->shape_pieces_count) return layout->clusters;
	if (!layout->shape_cache->clusters) {
		layout->shape_cache->clusters = skb_malloc((size_t)layout->clusters_count * sizeof(skb_cluster_t));
		for (int32_t i = 0; i < layout->clusters_count; ++i)
			layout->shape_cache->clusters[i] = skb__layout_cluster_at(layout, i);
	}
	return layout->shape_cache->clusters;
}

int32_t skb_layout_get_decorations_count(const skb_layout_t* layout)
{
	assert(layout);
	return layout->decorations_count;
}

const skb_decoration_t* skb_layout_get_decorations(const skb_layout_t* layout)
{
	assert(layout);
	return layout->decorations;
}

int32_t skb_layout_get_lines_count(const skb_layout_t* layout)
{
	assert(layout);
	return layout->lines_count;
}

const skb_layout_line_t* skb_layout_get_lines(const skb_layout_t* layout)
{
	assert(layout);
	if (!layout->row_pieces_count) return layout->lines;
	if (!layout->row_cache->lines) {
		layout->row_cache->lines = skb_malloc((size_t)layout->lines_count * sizeof(*layout->row_cache->lines));
		for (int32_t i = 0; i < layout->lines_count; ++i)
			layout->row_cache->lines[i] = skb_layout_get_line_at(layout, i);
	}
	return layout->row_cache->lines;
}

skb_layout_line_t skb_layout_get_line_at(const skb_layout_t* layout, int32_t index)
{
	assert(layout && index >= 0 && index < layout->lines_count);
	if (!layout->row_pieces_count) return layout->lines[index];
	const skb__row_piece_t* piece = skb__row_piece_at(layout, index);
	skb_layout_line_t line = piece->block->lines[piece->source_start + index - piece->destination_start];
	line.text_range.start += piece->text_delta; line.text_range.end += piece->text_delta;
	line.last_grapheme_offset += piece->text_delta;
	const int32_t row_delta = piece->destination_start - piece->source_start;
	line.layout_run_range.start += row_delta; line.layout_run_range.end += row_delta;
	return line;
}

skb_attribute_set_t skb_layout_get_layout_run_attributes(const skb_layout_t* layout, const skb_layout_run_t* run)
{
	assert(layout);
	assert(run);
	return skb__get_run_attributes(layout, run->attributes_range);
}

skb_rect2_t skb_layout_get_layout_run_content_bounds(const skb_layout_t* layout, const skb_layout_run_t* run)
{
	assert(layout);
	assert(run);
	return (skb_rect2_t) {
		.x = run->bounds.x + run->padding.left,
		.y = run->bounds.y + run->padding.top,
		.width = run->bounds.width - (run->padding.left + run->padding.right),
		.height = run->bounds.height - (run->padding.top + run->padding.bottom),
	};
}

skb_rect2_t skb_layout_get_bounds(const skb_layout_t* layout)
{
	assert(layout);
	return layout->bounds;
}

skb_rect2_t skb_layout_get_content_bounds(const skb_layout_t* layout)
{
	assert(layout);
	return (skb_rect2_t) {
		.x = layout->bounds.x + layout->padding.left,
		.y = layout->bounds.y + layout->padding.top,
		.width = layout->bounds.width - (layout->padding.left + layout->padding.right),
		.height = layout->bounds.height - (layout->padding.top + layout->padding.bottom),
	};
}

skb_padding2_t skb_layout_get_padding(const skb_layout_t* layout)
{
	assert(layout);
	return layout->padding;
}

uint32_t skb_layout_get_flags(const skb_layout_t* layout)
{
	assert(layout);
	return layout->flags;
}

float skb_layout_get_advance_y(const skb_layout_t* layout)
{
	assert(layout);
	return layout->advance_y;
}

skb_text_direction_t skb_layout_get_resolved_direction(const skb_layout_t* layout)
{
	assert(layout);
	return layout->resolved_direction;
}

int32_t skb_layout_get_next_grapheme_offset(const skb_layout_t* layout, int32_t text_offset)
{
	assert(layout);

	text_offset = skb_clampi(text_offset, 0, layout->text_count); // We allow one past the last codepoint as valid insertion point.

	// Find end of the current grapheme.
	while (text_offset < layout->text_count && !(skb__layout_text_property_at(layout, text_offset).flags & SKB_TEXT_PROP_GRAPHEME_BREAK))
		text_offset++;

	if (text_offset >= layout->text_count)
		return layout->text_count;

	// Step over.
	text_offset++;

	return text_offset;
}

int32_t skb_layout_get_prev_grapheme_offset(const skb_layout_t* layout, int32_t text_offset)
{
	assert(layout);

	text_offset = skb_clampi(text_offset, 0, layout->text_count); // We allow one past the last codepoint as valid insertion point.

	if (!layout->text_count)
		return text_offset;

	// Find begining of the current grapheme.
	if (layout->text_count) {
		while ((text_offset - 1) >= 0 && !(skb__layout_text_property_at(layout, text_offset - 1).flags & SKB_TEXT_PROP_GRAPHEME_BREAK))
			text_offset--;
	}

	if (text_offset <= 0)
		return 0;

	// Step over.
	text_offset--;

	// Find beginning of the previous grapheme.
	while ((text_offset - 1) >= 0 && !(skb__layout_text_property_at(layout, text_offset - 1).flags & SKB_TEXT_PROP_GRAPHEME_BREAK))
		text_offset--;

	return text_offset;
}


int32_t skb_layout_align_grapheme_offset(const skb_layout_t* layout, int32_t text_offset)
{
	assert(layout);

	text_offset = skb_clampi(text_offset, 0, layout->text_count); // We allow one past the last codepoint as valid insertion point.

	if (!layout->text_count)
		return text_offset;

	// Find beginning of the current grapheme.
	while ((text_offset - 1) >= 0 && !(skb__layout_text_property_at(layout, text_offset - 1).flags & SKB_TEXT_PROP_GRAPHEME_BREAK))
		text_offset--;

	if (text_offset <= 0)
		return 0;

	return text_offset;
}


skb_text_position_t skb__caret_prune_control_eol(const skb_layout_t* layout, const skb_layout_line_t* line, skb_text_position_t caret)
{
	if (layout->text_count > 0) {
		// If the caret is at the leading edge of a control character and the end of line, move it to trailing.
		// This is used for selection, mouse drag can place the caret at the "forbidden" location, but mouse click should not.
		// A final empty line names the document-end insertion position, not a character.
		if ((caret.affinity == SKB_AFFINITY_LEADING || caret.affinity == SKB_AFFINITY_EOL) &&
			caret.offset == line->last_grapheme_offset && caret.offset >= 0 && caret.offset < layout->text_count) {
			if (skb__layout_text_property_at(layout, line->last_grapheme_offset).flags & SKB_TEXT_PROP_CONTROL) {
				caret.affinity = SKB_AFFINITY_TRAILING;
			}
		}
	}

	return caret;
}

int32_t skb_layout_get_line_index(const skb_layout_t* layout, skb_text_position_t pos)
{
	assert(layout);

	// Find the last row starting at or before the offset, including duplicate
	// starts. Preserve the first-row default for negative offsets/empty layouts.
	int32_t lo = 0, hi = layout->lines_count;
	while (lo < hi) {
		const int32_t mid = lo + (hi - lo) / 2;
		if (skb_layout_get_line_at(layout, mid).text_range.start <= pos.offset) lo = mid + 1;
		else hi = mid;
	}
	return lo > 0 ? lo - 1 : 0;
}

int32_t skb_layout_get_offset_from_text_position(const skb_layout_t* layout, skb_text_position_t pos)
{
	assert(layout);

	if (pos.affinity == SKB_AFFINITY_LEADING || pos.affinity == SKB_AFFINITY_EOL)
		return skb_layout_get_next_grapheme_offset(layout, pos.offset);
	return skb_clampi(pos.offset, 0, layout->text_count);
}

static skb_range_t skb__get_layout_run_text_range(const skb_layout_t* layout, int32_t run_idx)
{
	const skb_layout_run_t layout_run_value = skb_layout_get_layout_run_at(layout, run_idx);
	const skb_layout_run_t* layout_run = &layout_run_value;
	if (skb_range_is_empty(layout_run->cluster_range))
		return (skb_range_t){0};

	const skb_cluster_t first_cluster_value = skb__layout_cluster_at(layout, layout_run->cluster_range.start);
	const skb_cluster_t* first_cluster = &first_cluster_value;
	const skb_cluster_t last_cluster_value = skb__layout_cluster_at(layout, layout_run->cluster_range.end - 1);
	const skb_cluster_t* last_cluster = &last_cluster_value;
	return (skb_range_t) {
		.start = first_cluster->text_offset,
		.end = last_cluster->text_offset + last_cluster->text_count,
	};
}

static int32_t skb__get_layout_run_index(const skb_layout_t* layout, skb_text_position_t pos)
{
	if (pos.offset < 0 || pos.offset >= layout->text_count)
		return SKB_INVALID_INDEX;

	// Binary search the line which contains the text offset.
	if (!layout->lines_count) return SKB_INVALID_INDEX;
	const int32_t line_idx = skb_layout_get_line_index(layout, pos);

	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;
	if (pos.offset >= line->text_range.start && pos.offset < line->text_range.end) {
		for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
			const skb_range_t run_text_range = skb__get_layout_run_text_range(layout, ri);
			if (pos.offset >= run_text_range.start && pos.offset < run_text_range.end)
				return ri;
		}
	}
	return SKB_INVALID_INDEX;
}

skb_text_direction_t skb_layout_get_text_direction_at(const skb_layout_t* layout, skb_text_position_t pos)
{
	assert(layout);
	const int32_t run_idx = skb__get_layout_run_index(layout, pos);
	if (run_idx != SKB_INVALID_INDEX)
		return skb_layout_get_layout_run_at(layout, run_idx).direction;
	return layout->resolved_direction;
}

skb_text_position_t skb_layout_hit_test_at_line(const skb_layout_t* layout, skb_movement_type_t type, int32_t line_idx, float hit_x)
{
	assert(layout);

	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;

	skb_text_position_t result = {0};

	if (hit_x < line->bounds.x) {
		if (skb_is_rtl(layout->resolved_direction)) {
			result = (skb_text_position_t) {
				.offset = line->last_grapheme_offset,
				.affinity = SKB_AFFINITY_EOL,
			};
		} else {
			result = (skb_text_position_t) {
				.offset = line->text_range.start,
				.affinity = SKB_AFFINITY_SOL,
			};
		}
	} else if (hit_x >= (line->bounds.x + line->bounds.width)) {
		if (skb_is_rtl(layout->resolved_direction)) {
			result = (skb_text_position_t) {
				.offset = line->text_range.start,
				.affinity = SKB_AFFINITY_SOL,
			};
		} else {
			result = (skb_text_position_t) {
				.offset = line->last_grapheme_offset,
				.affinity = SKB_AFFINITY_EOL,
			};
		}
	} else {

		skb_caret_iterator_t caret_iter = skb_caret_iterator_make(layout, line_idx);

		float x = 0.f;
		float advance = 0.f;
		float mid_point = 0.f;
		skb_caret_iterator_result_t left = {0};
		skb_caret_iterator_result_t right = {0};

		while (skb_caret_iterator_next(&caret_iter, &x, &advance, &mid_point, &left, &right)) {
			if (hit_x < x) {
				result = left.text_position;
				break;
			}
			if (hit_x < x + mid_point) {
				result = right.text_position;
				break;
			}
		}
	}

	if (type ==	SKB_MOVEMENT_CARET) {
		// When placing caret, do not allow to place caret after the newline character.
		// Selection can get there, though, so that we can select a whole line.
		result = skb__caret_prune_control_eol(layout, line, result);
	}

	return result;
}

skb_text_position_t skb_layout_hit_test(const skb_layout_t* layout, skb_movement_type_t type, float hit_x, float hit_y)
{
	assert(layout);

	if (layout->lines_count == 0)
		return (skb_text_position_t){0};

	// Find the row the hit position is at.
	int32_t line_idx = layout->lines_count - 1;
	for (int32_t i = 0; i < layout->lines_count; i++) {
		const skb_layout_line_t line_value = skb_layout_get_line_at(layout, i);
		const skb_layout_line_t* line = &line_value;
		const float bot_y = line->bounds.y + -line->ascender + line->descender;
		if (hit_y < bot_y) {
			line_idx = i;
			break;
		}
	}

	return skb_layout_hit_test_at_line(layout, type, line_idx, hit_x);
}



skb_layout_content_hit_t skb_layout_hit_test_content_at_line(const skb_layout_t* layout, int32_t line_idx, float hit_x)
{
	assert(layout);

	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;

	skb_layout_content_hit_t result = { 0 };

	if (hit_x > line->bounds.x && hit_x < (line->bounds.x + line->bounds.width)) {
		for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
			const skb_layout_run_t run_value = skb_layout_get_layout_run_at(layout, ri);
			const skb_layout_run_t* run = &run_value;
			if (hit_x < (run->bounds.x + run->bounds.width)) {
				const intptr_t content_id = run->content_id;
				if (content_id != 0) {
					result.line_idx = line_idx;
					result.layout_run_idx = ri;
					result.content_id = run->content_id;
				}
				break;
			}
		}
	}

	return result;
}

skb_layout_content_hit_t skb_layout_hit_test_content(const skb_layout_t* layout, float hit_x, float hit_y)
{
	assert(layout);

	if (layout->lines_count == 0)
		return (skb_layout_content_hit_t){ 0 };

	if (hit_y < layout->bounds.y || hit_y > (layout->bounds.y + layout->bounds.height))
		return (skb_layout_content_hit_t){ 0 };

	// Find the row the hit position is at.
	int32_t line_idx = layout->lines_count - 1;
	for (int32_t i = 0; i < layout->lines_count; i++) {
		const skb_layout_line_t line_value = skb_layout_get_line_at(layout, i);
		const skb_layout_line_t* line = &line_value;
		const float bot_y = line->bounds.y + -line->ascender + line->descender;
		if (hit_y < bot_y) {
			line_idx = i;
			break;
		}
	}

	return skb_layout_hit_test_content_at_line(layout, line_idx, hit_x);
}

void skb_layout_get_content_run_bounds_bounds_at_line_by_id(const skb_layout_t* layout, int32_t line_idx, intptr_t content_id, skb_content_rect_func_t* callback, void* context)
{
	assert(layout);
	assert(callback);

	// If run id is invalid, nothing to do.
	if (content_id == 0)
		return;

	if (line_idx < 0 || line_idx >= layout->lines_count)
		return;

	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;

	for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
		const skb_layout_run_t run_value = skb_layout_get_layout_run_at(layout, ri);
		const skb_layout_run_t* run = &run_value;
		if (run->content_id == content_id) {
			// Combine consecutive runs of same span into one rectangle.
			skb_rect2_t rect = run->bounds;
			while (ri+1 < line->layout_run_range.end && (int32_t)skb_layout_get_layout_run_at(layout, ri+1).content_id == content_id) {
				const skb_layout_run_t next_run_value = skb_layout_get_layout_run_at(layout, ri+1);
				const skb_layout_run_t* next_run = &next_run_value;
				rect = skb_rect2_union(rect, next_run->bounds);
				ri++;
			}
			callback(rect, ri, line_idx, context);
		}
	}
}

void skb_layout_get_content_run_bounds_by_id(const skb_layout_t* layout, intptr_t content_id, skb_content_rect_func_t* callback, void* context)
{
	assert(layout);
	assert(callback);

	// If run id is invalid, nothing to do.
	if (content_id == 0)
		return;

	for (int32_t li = 0; li < layout->lines_count; li++) {
		const skb_layout_line_t line_value = skb_layout_get_line_at(layout, li);
		const skb_layout_line_t* line = &line_value;

		for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
			const skb_layout_run_t run_value = skb_layout_get_layout_run_at(layout, ri);
			const skb_layout_run_t* run = &run_value;
			if (run->content_id == content_id) {
				// Combine consecutive runs of same span into one rectangle.
				skb_rect2_t rect = run->bounds;
				while (ri+1 < line->layout_run_range.end && (int32_t)skb_layout_get_layout_run_at(layout, ri+1).content_id == content_id) {
					const skb_layout_run_t next_run_value = skb_layout_get_layout_run_at(layout, ri+1);
					const skb_layout_run_t* next_run = &next_run_value;
					rect = skb_rect2_union(rect, next_run->bounds);
					ri++;
				}
				callback(rect, ri, li, context);
			}
		}
	}
}

skb_text_position_t skb__sanitize_offset(const skb_layout_t* layout, const skb_layout_line_t* line, const skb_text_position_t caret)
{
	bool start_of_line = false;
	bool end_of_line = false;
	int32_t offset = caret.offset;
	if (offset < line->text_range.start) {
		offset = line->text_range.start;
		start_of_line = true;
	}
	if (offset > line->last_grapheme_offset) {
		offset = line->last_grapheme_offset;
		end_of_line = true;
	}

	// Make sure the offset is at the beginning of a grapheme.
	offset = skb_layout_align_grapheme_offset(layout, offset);

	uint8_t affinity = caret.affinity;
	if (affinity == SKB_AFFINITY_NONE)
		affinity = SKB_AFFINITY_TRAILING;

	if (affinity == SKB_AFFINITY_EOL && offset != line->last_grapheme_offset)
		affinity = SKB_AFFINITY_LEADING;
	if (affinity == SKB_AFFINITY_SOL && offset != line->text_range.start)
		affinity = SKB_AFFINITY_TRAILING;

	// Set out of bounds indices to SOL/EOL. This can happen e.g. with insert position.
	if (start_of_line && offset == line->text_range.start)
		affinity = SKB_AFFINITY_SOL;
	if (end_of_line && offset == line->last_grapheme_offset)
		affinity = SKB_AFFINITY_EOL;

	return (skb_text_position_t) {
		.offset = offset,
		.affinity = affinity,
	};
}

skb_caret_info_t skb_layout_get_caret_info_at_line(const skb_layout_t* layout, int32_t line_idx, skb_text_position_t pos)
{
	assert(layout);
	if (layout->lines_count == 0)
		return (skb_caret_info_t) { 0 };
	if (line_idx < 0 || line_idx >= layout->lines_count)
		return (skb_caret_info_t) { 0 };

	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;
	pos = skb__sanitize_offset(layout, line, pos);

	skb_caret_info_t caret_info = {
		.x = line->bounds.x,
		.y = line->baseline,
		.slope = 0.f,
		.ascender = line->ascender,
		.descender = line->descender,
		.direction = layout->resolved_direction,
	};

	// Skip synthetic content
	if (line->layout_run_range.start != line->layout_run_range.end && skb_layout_get_layout_run_at(layout, line->layout_run_range.start).content_run_idx == SKB_INVALID_INDEX) {
		const skb_layout_run_t first_run_value = skb_layout_get_layout_run_at(layout, line->layout_run_range.start);
		const skb_layout_run_t* first_run = &first_run_value;
		caret_info.x += first_run->bounds.width;
	}

	skb_caret_iterator_t caret_iter = skb_caret_iterator_make(layout, line_idx);

	// Caret style is picked from previous character.
	int32_t caret_style_text_offset = skb_layout_get_offset_from_text_position(layout, pos);
	caret_style_text_offset = skb_layout_get_prev_grapheme_offset(layout, caret_style_text_offset);
	caret_style_text_offset = skb_clampi(caret_style_text_offset, line->text_range.start, skb_maxi(0, line->text_range.end - 1));

	int32_t layout_run_idx = SKB_INVALID_INDEX;
	int32_t glyph_idx = SKB_INVALID_INDEX;
	float x = 0.f;
	float advance = 0.f;
	float mid_point = 0.f;
	skb_caret_iterator_result_t left = {0};
	skb_caret_iterator_result_t right = {0};
	bool found_x = false;
	bool found_style = false;
	const int32_t requested_offset = skb_layout_get_offset_from_text_position(layout, pos);
	int32_t nearest_distance = layout->text_count + 1;
	skb_caret_iterator_result_t nearest = {0};
	float nearest_x = caret_info.x;

	while (skb_caret_iterator_next(&caret_iter, &x, &advance, &mid_point, &left, &right) && (!found_style || !found_x)) {

		// A missing glyph can omit the requested affinity while a neighboring caret
		// still represents the same insertion offset. Retain its visual position.
		const skb_caret_iterator_result_t candidates[] = {left, right};
		for (int32_t i = 0; i < 2; i++) {
			const int32_t offset = skb_layout_get_offset_from_text_position(layout, candidates[i].text_position);
			const int32_t distance = offset < requested_offset ? requested_offset - offset : offset - requested_offset;
			if (distance < nearest_distance) {
				nearest_distance = distance;
				nearest = candidates[i];
				nearest_x = x;
			}
		}

		if (left.text_position.offset == caret_style_text_offset && left.text_position.affinity == SKB_AFFINITY_TRAILING) {
			layout_run_idx = left.layout_run_idx;
			glyph_idx = left.glyph_idx;
			found_style = true;
		}
		if (right.text_position.offset == caret_style_text_offset && right.text_position.affinity == SKB_AFFINITY_TRAILING) {
			layout_run_idx = right.layout_run_idx;
			glyph_idx = right.glyph_idx;
			found_style = true;
		}

		if (left.text_position.offset == pos.offset && left.text_position.affinity == pos.affinity) {
			caret_info.x = x;
			caret_info.direction = left.direction;
			found_x = true;
		}
		if (right.text_position.offset == pos.offset && right.text_position.affinity == pos.affinity) {
			caret_info.x = x;
			caret_info.direction = right.direction;
			found_x = true;
		}
	}

	if (!found_x && nearest_distance <= layout->text_count) {
		caret_info.x = nearest_x;
		caret_info.direction = nearest.direction;
		if (!found_style) {
			layout_run_idx = nearest.layout_run_idx;
			glyph_idx = nearest.glyph_idx;
		}
	}

	if (layout_run_idx == SKB_INVALID_INDEX) {
		// Failed to find a caret position. This can be due to text getting clipped due to overflow attribute.
		// Find run that is closest in text range.
		int32_t min_diff = layout->text_count;

		for (int32_t i = line->layout_run_range.start; i < line->layout_run_range.end; i++) {
			const skb_layout_run_t run_value = skb_layout_get_layout_run_at(layout, i);
			const skb_layout_run_t* run = &run_value;
			// Skip markers and ellipsis as they dont have valid text range.
			if (run->flags & (SKB_LAYOUT_RUN_IS_LIST_MARKER | SKB_LAYOUT_RUN_IS_ELLIPSIS))
				continue;
			const skb_range_t text_range = skb__get_layout_run_text_range(layout, i);
			if (pos.offset < text_range.start) {
				int32_t diff = text_range.start - pos.offset;
				if (diff < min_diff) {
					min_diff = diff;
					layout_run_idx = i;
					glyph_idx = run->glyph_range.start;
					caret_info.x = run->bounds.x;
					caret_info.direction = run->direction;
				}
			}
			if (pos.offset >= text_range.end) {
				int32_t diff = pos.offset - text_range.end;
				if (diff < min_diff) {
					min_diff = diff;
					layout_run_idx = i;
					glyph_idx = run->glyph_range.end - 1;
					caret_info.x = run->bounds.x + run->bounds.width;
					caret_info.direction = run->direction;
				}
			}
		}
	}

	if (layout_run_idx != SKB_INVALID_INDEX && glyph_idx != SKB_INVALID_INDEX) {
		const skb_layout_run_t layout_run_value = skb_layout_get_layout_run_at(layout, layout_run_idx);
		const skb_layout_run_t* layout_run = &layout_run_value;
		const float font_size = layout_run->font_size;
		const skb_font_handle_t font_handle = layout_run->font_handle;

		const skb_glyph_t glyph_value = skb__layout_glyph_at(layout, glyph_idx);
		const skb_glyph_t* glyph = &glyph_value;
		caret_info.y = glyph->offset_y;

		if (font_handle) {
			const skb_font_metrics_t font_metrics = skb_font_get_metrics(layout->params.font_collection, font_handle);
			const skb_caret_metrics_t caret_metrics = skb_font_get_caret_metrics(layout->params.font_collection, font_handle);
			caret_info.ascender = font_metrics.ascender * font_size;
			caret_info.descender = font_metrics.descender * font_size;
			caret_info.slope = caret_metrics.slope;
		}
	}

	return caret_info;
}

skb_caret_info_t skb_layout_get_caret_info_at(const skb_layout_t* layout, skb_text_position_t pos)
{
	assert(layout);
	if (layout->lines_count == 0)
		return (skb_caret_info_t){0};

	const int32_t line_idx = skb_layout_get_line_index(layout, pos);

	return skb_layout_get_caret_info_at_line(layout, line_idx, pos);
}


skb_text_position_t skb_layout_get_line_start_at(const skb_layout_t* layout, skb_text_position_t pos)
{
	assert(layout);
	if (layout->lines_count == 0)
		return (skb_text_position_t){0};

	const int32_t line_idx = skb_layout_get_line_index(layout, pos);
	assert(line_idx >= 0 && line_idx < layout->lines_count);

	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;
	skb_text_position_t result = {
		.offset = line->text_range.start,
		.affinity = SKB_AFFINITY_SOL,
	};
	return result;
}

skb_text_position_t skb_layout_get_line_end_at(const skb_layout_t* layout, skb_text_position_t pos)
{
	assert(layout);
	if (layout->lines_count == 0)
		return (skb_text_position_t){0};

	const int32_t line_idx = skb_layout_get_line_index(layout, pos);
	assert(line_idx >= 0 && line_idx < layout->lines_count);

	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;
	skb_text_position_t result = {
		.offset = line->last_grapheme_offset,
		.affinity = SKB_AFFINITY_EOL,
	};
	return skb__caret_prune_control_eol(layout, line, result);
}

skb_text_position_t skb_layout_get_word_start_at(const skb_layout_t* layout, skb_text_position_t pos)
{
	assert(layout);
	if (layout->lines_count == 0)
		return (skb_text_position_t){0};

	const int32_t line_idx = skb_layout_get_line_index(layout, pos);
	assert(line_idx >= 0 && line_idx < layout->lines_count);
	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;

	pos = skb__sanitize_offset(layout, line, pos);

	// Not using insert position here, since we want to start from the "character" the user has hit.
	int32_t offset = pos.offset;

	while (offset > 0) {
		if (skb__layout_text_property_at(layout, offset-1).flags & SKB_TEXT_PROP_WORD_BREAK) {
			offset = skb_layout_align_grapheme_offset(layout, offset);
			break;
		}
		offset--;
	}

	if (offset < 0)
		offset = 0;

	return (skb_text_position_t) {
		.offset = offset,
		.affinity = SKB_AFFINITY_TRAILING,
	};
}

skb_text_position_t skb_layout_get_word_end_at(const skb_layout_t* layout, skb_text_position_t pos)
{
	assert(layout);
	if (layout->lines_count == 0)
		return (skb_text_position_t){0};

	const int32_t line_idx = skb_layout_get_line_index(layout, pos);
	assert(line_idx >= 0 && line_idx < layout->lines_count);
	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;

	pos = skb__sanitize_offset(layout, line, pos);

	// Not using insert position here, since we want to start from the "character" the user has hit.
	int32_t offset = pos.offset;

	while (offset < layout->text_count) {
		if (skb__layout_text_property_at(layout, offset).flags & SKB_TEXT_PROP_WORD_BREAK) {
			offset = skb_layout_align_grapheme_offset(layout, offset);
			break;
		}
		offset++;
	}

	if (offset >= layout->text_count)
		offset = skb_layout_align_grapheme_offset(layout, layout->text_count-1);

	return (skb_text_position_t) {
		.offset = offset,
		.affinity = SKB_AFFINITY_LEADING,
	};
}

skb_text_position_t skb_layout_get_text_range_ordered_start(const skb_layout_t* layout, skb_text_range_t text_range)
{
	assert(layout);

	const int32_t start_offset = skb_layout_get_offset_from_text_position(layout, text_range.start);
	const int32_t end_offset = skb_layout_get_offset_from_text_position(layout, text_range.end);

	if (skb_is_rtl(layout->resolved_direction))
		return start_offset > end_offset ? text_range.start : text_range.end;

	return start_offset <= end_offset ? text_range.start : text_range.end;
}

skb_text_position_t skb_layout_get_text_range_ordered_end(const skb_layout_t* layout, skb_text_range_t text_range)
{
	assert(layout);

	const int32_t start_offset = skb_layout_get_offset_from_text_position(layout, text_range.start);
	const int32_t end_offset = skb_layout_get_offset_from_text_position(layout, text_range.end);

	if (skb_is_rtl(layout->resolved_direction))
		return start_offset <= end_offset ? text_range.start : text_range.end;

	return start_offset > end_offset ? text_range.start : text_range.end;
}

skb_range_t skb_layout_get_offset_range_from_text_range(const skb_layout_t* layout, skb_text_range_t text_range)
{
	assert(layout);

	int32_t start_offset = skb_layout_get_offset_from_text_position(layout, text_range.start);
	int32_t end_offset = skb_layout_get_offset_from_text_position(layout, text_range.end);
	return (skb_range_t) {
		.start = skb_mini(start_offset, end_offset),
		.end = skb_maxi(start_offset, end_offset),
	};
}

int32_t skb_layout_get_text_range_count(const skb_layout_t* layout, skb_text_range_t text_range)
{
	assert(layout);

	const skb_range_t range = skb_layout_get_offset_range_from_text_range(layout, text_range);
	return range.end - range.start;
}

void skb_layout_iterate_text_range_bounds(const skb_layout_t* layout, skb_text_range_t text_range, skb_text_range_bounds_func_t* callback, void* context)
{
	assert(layout);

	skb_layout_iterate_text_range_bounds_with_offset(layout, (skb_vec2_t){0}, text_range, callback, context);
}

void skb_layout_iterate_text_range_bounds_with_offset(const skb_layout_t* layout, skb_vec2_t offset, skb_text_range_t text_range, skb_text_range_bounds_func_t* callback, void* context)
{
	assert(layout);
	assert(callback);

	skb_range_t sel_range = skb_layout_get_offset_range_from_text_range(layout, text_range);

	for (int32_t li = 0; li < layout->lines_count; li++) {
		const skb_layout_line_t line_value = skb_layout_get_line_at(layout, li);
		const skb_layout_line_t* line = &line_value;
		if (skb_range_overlap((skb_range_t){line->text_range.start, line->text_range.end}, sel_range)) {

			skb_range_t rect_text_range = {0};
			float rect_start_x = line->bounds.x;
			float rect_end_x = line->bounds.x;
			float x = line->bounds.x;
			bool prev_is_right_adjacent = false;

			for (int32_t ri = line->layout_run_range.start; ri < line->layout_run_range.end; ri++) {
				const skb_layout_run_t layout_run_value = skb_layout_get_layout_run_at(layout, ri);
				const skb_layout_run_t* layout_run = &layout_run_value;

				skb_range_t cluster_range = layout_run->cluster_range;
				int32_t cluster_range_delta = 1;
				if (skb_is_rtl(layout_run->direction)) {
					cluster_range.start = layout_run->cluster_range.end - 1;
					cluster_range.end = layout_run->cluster_range.start - 1;
					cluster_range_delta = -1;
				}

				const bool is_rtl = skb_is_rtl(layout_run->direction);

				x += layout_run->padding.left;

				for (int32_t ci = cluster_range.start; ci != cluster_range.end; ci += cluster_range_delta) {
					const skb_cluster_t cluster_value = skb__layout_cluster_at(layout, ci);
					const skb_cluster_t* cluster = &cluster_value;
					const skb_range_t cluster_text_range = { .start = cluster->text_offset, .end = cluster->text_offset + cluster->text_count };
					const skb_range_t cluster_glyph_range = { .start = cluster->glyphs_offset, .end = cluster->glyphs_offset + cluster->glyphs_count };

					float cluster_width = 0.f;
					for (int32_t gi = cluster_glyph_range.start; gi != cluster_glyph_range.end; gi++)
						cluster_width += skb__layout_shape_glyph_at(layout, gi).advance_x;

					skb_range_t selected_cluster_text_range = {
						.start = skb_maxi(cluster_text_range.start, sel_range.start),
						.end = skb_mini(cluster_text_range.end, sel_range.end)
					};

					if (selected_cluster_text_range.start < selected_cluster_text_range.end) {

						// Code codepoint_idx is inside this run.
						// Find number of graphemes and the grapheme index of the cp_offset
						int32_t grapheme_start_idx = 0;
						int32_t grapheme_end_idx = 0;
						int32_t grapheme_count = 0;

						for (int32_t cp_offset = cluster_text_range.start; cp_offset < cluster_text_range.end; cp_offset++) {
							if (cp_offset == selected_cluster_text_range.start)
								grapheme_start_idx = grapheme_count;
							if (cp_offset == selected_cluster_text_range.end)
								grapheme_end_idx = grapheme_count;
							if (skb__layout_text_property_at(layout, cp_offset).flags & SKB_TEXT_PROP_GRAPHEME_BREAK)
								grapheme_count++;
						}
						if (selected_cluster_text_range.end == cluster_text_range.end)
							grapheme_end_idx = grapheme_count;

						// Interpolate caret location.
						float start_u = (float)(grapheme_start_idx) / (float)grapheme_count;
						float end_u = (float)(grapheme_end_idx) / (float)grapheme_count;

						if (is_rtl) {
							float u = start_u;
							start_u = 1.f - end_u;
							end_u = 1.f - u;
						}

						bool is_left_adjacent = false;
						bool is_right_adjacent = false;
						if (is_rtl) {
							is_left_adjacent = selected_cluster_text_range.end == cluster_text_range.end;
							is_right_adjacent = selected_cluster_text_range.start == cluster_text_range.start;
						} else {
							is_left_adjacent = selected_cluster_text_range.start == cluster_text_range.start;
							is_right_adjacent = selected_cluster_text_range.end == cluster_text_range.end;
						}

						if (prev_is_right_adjacent && is_left_adjacent) {
							// Adjacent, merge with existing.
							rect_text_range.start = skb_mini(rect_text_range.start, selected_cluster_text_range.start);
							rect_text_range.end = skb_maxi(rect_text_range.end, selected_cluster_text_range.end);
							rect_end_x = x + cluster_width * end_u;
						} else {
							// Start new rect
							if (skb_absf(rect_end_x - rect_start_x) > 0.01f) {
								skb_rect2_t rect = {
									.x = offset.x + rect_start_x,
									.y = offset.y + line->baseline + line->ascender,
									.width = rect_end_x - rect_start_x,
									.height = -line->ascender + line->descender,
								};
								callback(rect, context);
							}
							rect_text_range.start = selected_cluster_text_range.start;
							rect_text_range.end = selected_cluster_text_range.end;
							rect_start_x = x + cluster_width * start_u;
							rect_end_x = x + cluster_width * end_u;
						}

						prev_is_right_adjacent = is_right_adjacent;
					} else {
						prev_is_right_adjacent = 0;
					}

					x += cluster_width;
				}

				if (skb_absf(rect_end_x - rect_start_x) > 0.01f) {
					// Output rect.
					skb_rect2_t rect = {
						.x = offset.x + rect_start_x,
						.y = offset.y + line->baseline + line->ascender,
						.width = rect_end_x - rect_start_x,
						.height = -line->ascender + line->descender,
					};
					callback(rect, context);
				}

				x += layout_run->padding.right;
			}
		}
	}
}

static int32_t render__get_indent_level(int32_t level, int32_t max_levels)
{
	return skb_maxi(0, (level < 0) ? (max_levels + 1 + level) : level);
}

skb_layout_indent_decoration_info_t skb_layout_get_indent_decoration_info(const skb_layout_t* layout)
{
	assert(layout);

	skb_layout_indent_decoration_info_t info = {0};

	// Indent decoration
	skb_attribute_indent_decoration_t indent_decoration = skb_attributes_get_indent_decoration(layout->params.layout_attributes, layout->params.attribute_collection);
	if (indent_decoration.width < 1e-6f)
		return info;

	const skb_attribute_paragraph_padding_t paragraph_padding = skb_attributes_get_paragraph_padding(layout->params.layout_attributes, layout->params.attribute_collection);
	const skb_attribute_indent_increment_t indent_increment = skb_attributes_get_indent_increment(layout->params.layout_attributes, layout->params.attribute_collection);
	const int32_t indent_level = skb_attributes_get_indent_level(layout->params.layout_attributes, layout->params.attribute_collection);
	const int32_t min_level = render__get_indent_level(indent_decoration.min_level, indent_level);
	const int32_t max_level = skb_mini(indent_level, render__get_indent_level(indent_decoration.max_level, indent_level));
	if (max_level < min_level)
		return info;

	if (skb_is_rtl(skb_layout_get_resolved_direction(layout))) {
		const float x = layout->bounds.x + layout->bounds.width - paragraph_padding.start + indent_decoration.offset_x - indent_decoration.width;
		info.level_increment = -indent_increment.level_increment;
		info.x = x + (float)min_level * info.level_increment;
	} else {
		const float x = layout->bounds.x + paragraph_padding.start - indent_decoration.offset_x;
		info.level_increment = indent_increment.level_increment;
		info.x = x + (float)min_level * info.level_increment;
	}

	info.y = layout->bounds.y;
	info.height = layout->bounds.height;
	info.width = indent_decoration.width;
	info.levels = (max_level+1) - min_level;

	return info;
}

// Initializes the iterator to iterate over graphemes in the cluster.
static bool skb__init_cluster_iter(skb_caret_iterator_t* iter)
{
	const skb_layout_t* layout = iter->layout;

	if (iter->cluster_idx == iter->cluster_end) {
		iter->grapheme_pos = 0;
		iter->grapheme_end = 0;
		iter->advance = 0.f;
		iter->glyph_idx = SKB_INVALID_INDEX;
		return false;
	}

	skb_layout_run_t cur_layout_run_value = skb_layout_get_layout_run_at(layout, iter->layout_run_idx);
	const skb_layout_run_t* cur_layout_run = &cur_layout_run_value;
	const skb_cluster_t cur_cluster_value = skb__layout_cluster_at(layout, iter->cluster_idx);
	const skb_cluster_t* cur_cluster = &cur_cluster_value;
	skb_range_t text_range = { .start = cur_cluster->text_offset, .end = cur_cluster->text_offset + cur_cluster->text_count };
	skb_range_t glyph_range = { .start = cur_cluster->glyphs_offset, .end = cur_cluster->glyphs_offset + cur_cluster->glyphs_count };

	int32_t grapheme_count = 0;
	for (int32_t ti = text_range.start; ti < text_range.end; ti++) {
		if (skb__layout_text_property_at(layout, ti).flags & SKB_TEXT_PROP_GRAPHEME_BREAK)
			grapheme_count++;
	}

	float cluster_width = 0.f;
	for (int32_t gi = glyph_range.start; gi < glyph_range.end; gi++)
		cluster_width += skb__layout_shape_glyph_at(layout, gi).advance_x;

	iter->advance = (grapheme_count > 0) ? (cluster_width / (float)grapheme_count) : 0.f;

	if (skb_is_rtl(cur_layout_run->direction)) {
		iter->grapheme_pos = skb_layout_align_grapheme_offset(layout, text_range.end - 1);
		iter->grapheme_end = text_range.start - 1;
	} else {
		iter->grapheme_pos = text_range.start;
		iter->grapheme_end = text_range.end;
	}

	iter->glyph_idx = cur_cluster->glyphs_offset;

	return true;
}

skb_caret_iterator_t skb_caret_iterator_make(const skb_layout_t* layout, int32_t line_idx)
{
	assert(layout);
	assert(line_idx >= 0 && line_idx < layout->lines_count);

	const bool line_is_rtl = skb_is_rtl(layout->resolved_direction);
	skb_caret_iterator_t iter = {0};
	const skb_layout_line_t line_value = skb_layout_get_line_at(layout, line_idx);
	const skb_layout_line_t* line = &line_value;

	iter.layout = layout;
	iter.line_first_grapheme_offset = line->text_range.start;
	iter.line_last_grapheme_offset = line->last_grapheme_offset;
	iter.end_of_line = false;

	iter.x = line->bounds.x;
	iter.advance = 0.f;

	// Iterate over layout runs on the line.
	iter.layout_run_idx = line->layout_run_range.start;
	iter.layout_run_end = line->layout_run_range.end;

	// Prune layout runs that cannot be selected. These are generated content like list markers or ellipsis, and does not affect the text range below.
	if (iter.layout_run_idx != iter.layout_run_end && skb_layout_get_layout_run_at(layout, iter.layout_run_idx).content_run_idx == SKB_INVALID_INDEX) {
		const skb_layout_run_t first_run_value = skb_layout_get_layout_run_at(layout, iter.layout_run_idx);
		const skb_layout_run_t* first_run = &first_run_value;
		iter.x += first_run->bounds.width;
		iter.layout_run_idx++;
	}
	if (iter.layout_run_idx != iter.layout_run_end && skb_layout_get_layout_run_at(layout, iter.layout_run_end-1).content_run_idx == SKB_INVALID_INDEX)
		iter.layout_run_end--;

	// Previous caret is at the start of the line.
	if (line_is_rtl) {
		iter.pending_left.text_position.offset = iter.line_last_grapheme_offset;
		iter.pending_left.text_position.affinity = SKB_AFFINITY_EOL;
	} else {
		iter.pending_left.text_position.offset = iter.line_first_grapheme_offset;
		iter.pending_left.text_position.affinity = SKB_AFFINITY_SOL;
	}
	iter.pending_left.direction = layout->resolved_direction;
	iter.pending_left.layout_run_idx = line->layout_run_range.start;
	iter.pending_left.glyph_idx = SKB_INVALID_INDEX;
	iter.pending_left.cluster_idx = SKB_INVALID_INDEX;
	if (iter.layout_run_idx != iter.layout_run_end) {
		const skb_layout_run_t first_run_value = skb_layout_get_layout_run_at(layout, iter.layout_run_idx);
		const skb_layout_run_t* first_run = &first_run_value;
		iter.pending_left.glyph_idx = first_run->glyph_range.start;
		iter.pending_left.cluster_idx = skb_is_rtl(first_run->direction) ? first_run->cluster_range.end - 1 : first_run->cluster_range.start;
		iter.x += first_run->padding.left;
	}

	// Iterate over clusters on the layout run.
	if (iter.layout_run_idx != iter.layout_run_end) {
		const skb_layout_run_t first_run_value = skb_layout_get_layout_run_at(layout, iter.layout_run_idx);
		const skb_layout_run_t* first_run = &first_run_value;
		iter.cluster_idx = skb_is_rtl(first_run->direction) ? first_run->cluster_range.end - 1 : first_run->cluster_range.start;
		iter.cluster_end = skb_is_rtl(first_run->direction) ? first_run->cluster_range.start - 1 : first_run->cluster_range.end;
		iter.run_padding = first_run->padding.left;
	} else {
		iter.layout_run_idx = SKB_INVALID_INDEX;
		iter.layout_run_end = SKB_INVALID_INDEX;
		iter.end_of_runs = true;
	}

	// Iterate over graphemes on the cluster.
	skb__init_cluster_iter(&iter);

	return iter;
}

bool skb_caret_iterator_next(skb_caret_iterator_t* iter, float* x, float* advance, float* mid_point, skb_caret_iterator_result_t* left, skb_caret_iterator_result_t* right)
{
	assert(iter);
	assert(left);
	assert(right);
	assert(x);
	assert(advance);
	assert(mid_point);

	if (iter->end_of_line)
		return false;

	const skb_layout_t* layout = iter->layout;
	const bool line_is_rtl = skb_is_rtl(layout->resolved_direction);

	// Carry over from previous update.
	// Padding is applied separately from the advancement so that we get correct caret placement.
	*left = iter->pending_left;
	*x = iter->x;
	*advance = iter->advance + iter->run_padding;
	*mid_point = iter->run_padding + iter->advance * 0.5f;

	if (iter->end_of_runs) {
		// End of line
		if (line_is_rtl) {
			right->text_position.offset = iter->line_first_grapheme_offset;
			right->text_position.affinity = SKB_AFFINITY_SOL;
		} else {
			right->text_position.offset = iter->line_last_grapheme_offset;
			right->text_position.affinity = SKB_AFFINITY_EOL;
		}
		right->direction = layout->resolved_direction;
		if (iter->layout_run_end != SKB_INVALID_INDEX) {
			skb_layout_run_t cur_layout_run_value = skb_layout_get_layout_run_at(layout, iter->layout_run_end - 1);
			const skb_layout_run_t* cur_layout_run = &cur_layout_run_value;
			right->layout_run_idx = iter->layout_run_end - 1;
			right->glyph_idx = cur_layout_run->glyph_range.end - 1;
			right->cluster_idx = skb_is_rtl(cur_layout_run->direction) ? cur_layout_run->cluster_range.end - 1 : cur_layout_run->cluster_range.start;
		} else {
			right->layout_run_idx = SKB_INVALID_INDEX;
			right->glyph_idx = SKB_INVALID_INDEX;
			right->cluster_idx = SKB_INVALID_INDEX;
		}

		iter->end_of_line = true;
	} else {
		skb_layout_run_t cur_layout_run_value = skb_layout_get_layout_run_at(layout, iter->layout_run_idx);
		const skb_layout_run_t* cur_layout_run = &cur_layout_run_value;

		right->text_position.offset = iter->grapheme_pos;
		right->text_position.affinity = skb_is_rtl(cur_layout_run->direction) ? SKB_AFFINITY_LEADING : SKB_AFFINITY_TRAILING; // LTR = trailing;
		right->direction = cur_layout_run->direction;
		right->glyph_idx = iter->glyph_idx;
		right->cluster_idx = iter->cluster_idx;
		right->layout_run_idx = iter->layout_run_idx;

		iter->pending_left.text_position.offset = iter->grapheme_pos;
		iter->pending_left.text_position.affinity = skb_is_rtl(cur_layout_run->direction) ? SKB_AFFINITY_TRAILING : SKB_AFFINITY_LEADING; // LTR = leading;
		iter->pending_left.direction = cur_layout_run->direction;
		iter->pending_left.glyph_idx = iter->glyph_idx;
		iter->pending_left.cluster_idx = iter->cluster_idx;
		iter->pending_left.layout_run_idx = iter->layout_run_idx;

		// Advance to next state
		if (!iter->end_of_runs) {
			iter->x += iter->advance;
			iter->x += iter->run_padding;
			iter->run_padding = 0.f;

			// Advance cluster
			bool end_of_graphemes = false;
			if (skb_is_rtl(cur_layout_run->direction)) {
				iter->grapheme_pos = iter->grapheme_pos > 0 ? skb_layout_get_prev_grapheme_offset(layout, iter->grapheme_pos) : -1;
				end_of_graphemes = iter->grapheme_pos <= iter->grapheme_end;
			} else {
				iter->grapheme_pos = skb_layout_get_next_grapheme_offset(layout, iter->grapheme_pos);
				end_of_graphemes = iter->grapheme_pos >= iter->grapheme_end;
			}

			bool end_of_clusters = false;
			if (end_of_graphemes) {
				if (skb_is_rtl(cur_layout_run->direction))
					iter->cluster_idx--;
				else
					iter->cluster_idx++;
				end_of_clusters = iter->cluster_idx == iter->cluster_end;
				if (!end_of_clusters) {
					// Start new cluster
					skb__init_cluster_iter(iter);
				}
			}

			if (end_of_clusters) {
				iter->run_padding += cur_layout_run->padding.right;
				iter->layout_run_idx++;
				iter->end_of_runs = iter->layout_run_idx == iter->layout_run_end;
				if (!iter->end_of_runs) {
					// Start new run
					cur_layout_run_value = skb_layout_get_layout_run_at(layout, iter->layout_run_idx);
					iter->cluster_idx = skb_is_rtl(cur_layout_run->direction) ? cur_layout_run->cluster_range.end - 1 : cur_layout_run->cluster_range.start;
					iter->cluster_end = skb_is_rtl(cur_layout_run->direction) ? cur_layout_run->cluster_range.start - 1 : cur_layout_run->cluster_range.end;
					iter->run_padding += cur_layout_run->padding.left;
					// Start new cluster
					skb__init_cluster_iter(iter);
				}
			}
		}
	}

	return true;
}
