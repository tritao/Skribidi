// SPDX-FileCopyrightText: 2025 Mikko Mononen
// SPDX-License-Identifier: MIT

#include "test_macros.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "skribidi/skb_layout.h"
#include "skribidi/skb_font_collection.h"
#include "skb_layout_internal.h"

static int test_init(void)
{
	skb_layout_params_t layout_params = {
		.font_collection = NULL,
	};

	skb_layout_t* layout = skb_layout_create(&layout_params);
	ENSURE(layout != NULL);

	skb_layout_destroy(layout);

	return 0;
}

typedef struct coverage_fallback_context_t {
	int calls;
	bool provide_font;
} coverage_fallback_context_t;

static bool coverage_fallback(skb_font_collection_t* fonts, const char* lang, uint8_t script,
	uint8_t family, void* context)
{
	(void)lang; (void)script;
	coverage_fallback_context_t* request = context;
	request->calls++;
	return request->provide_font && skb_font_collection_add_font(fonts,
		"data/NotoColorEmoji-Regular.ttf", family, NULL) != 0;
}

static int test_missing_character_fallback(void)
{
	for (int provide_font = 0; provide_font < 2; provide_font++) {
		skb_temp_alloc_t* temp = skb_temp_alloc_create(4096);
		skb_font_collection_t* fonts = skb_font_collection_create();
		// Emoji-family matching ignores script, so this is a valid match with no smile glyph.
		ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_EMOJI, NULL));
		coverage_fallback_context_t context = {0, provide_font != 0};
		skb_font_collection_set_on_font_fallback(fonts, coverage_fallback, &context);
		skb_layout_params_t params = {.font_collection = fonts};
		skb_attribute_t attributes[] = {skb_attribute_make_font_size(15.f)};
		skb_layout_t* layout = skb_layout_create_utf8(temp, &params, "🙂🙂", -1,
			SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes));
		ENSURE(layout && skb_layout_get_glyphs_count(layout) == 2);
		ENSURE(context.calls == 1);
		const skb_glyph_t* glyphs = skb_layout_get_glyphs(layout);
		for (int i = 0; i < 2; i++) ENSURE((glyphs[i].gid != 0) == context.provide_font);
		skb_layout_destroy(layout);
		skb_font_collection_destroy(fonts);
		skb_temp_alloc_destroy(temp);
	}
	return 0;
}

static int test_missing_script(void)
{
	skb_temp_alloc_t* temp_alloc = skb_temp_alloc_create(1024);
	ENSURE(temp_alloc != NULL);

	skb_font_collection_t* font_collection = skb_font_collection_create();
	skb_font_handle_t font_handle = skb_font_collection_add_font(font_collection, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL);
	ENSURE(font_handle);

	skb_layout_params_t layout_params = {
		.font_collection = font_collection,
	};
	skb_attribute_t attributes[] = {
		skb_attribute_make_font_size(15.f),
	};

	// The loaded font should not support the script of the text. We should still get a valid layout, but with invalid glyphs.
	skb_layout_t* layout = skb_layout_create_utf8(temp_alloc, &layout_params, "今天天气晴朗", -1, SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes));
	ENSURE(layout != NULL);
	ENSURE(skb_layout_get_glyphs_count(layout) > 0);
	const skb_glyph_t* glyphs = skb_layout_get_glyphs(layout);
	ENSURE(glyphs[0].gid == 0);

	skb_layout_destroy(layout);
	skb_font_collection_destroy(font_collection);
	skb_temp_alloc_destroy(temp_alloc);

	return 0;
}

typedef struct render_glyph_test_context_t {
	int32_t count;
	bool valid;
	skb_font_handle_t expected_font;
} render_glyph_test_context_t;

static bool inspect_render_glyph(const skb_layout_render_glyph_t* glyph, void* context)
{
	render_glyph_test_context_t* test = (render_glyph_test_context_t*)context;
	if (glyph->font_handle != test->expected_font || glyph->glyph_id == 0 ||
		glyph->font_size <= 0.f || glyph->text_range.start < 0 ||
		glyph->text_range.start >= glyph->text_range.end) {
		test->valid = false;
		return false;
	}
	test->count++;
	return true;
}

static bool stop_after_one_render_glyph(const skb_layout_render_glyph_t* glyph, void* context)
{
	(void)glyph;
	int32_t* count = (int32_t*)context;
	(*count)++;
	return false;
}

static bool count_render_glyphs(const skb_layout_render_glyph_t* glyph, void* context)
{
	(void)glyph;
	int32_t* count = (int32_t*)context;
	(*count)++;
	return true;
}

static int test_render_glyph_iterator(void)
{
	skb_temp_alloc_t* temp_alloc = skb_temp_alloc_create(1024);
	skb_font_collection_t* font_collection = skb_font_collection_create();
	ENSURE(temp_alloc != NULL);
	ENSURE(font_collection != NULL);
	skb_font_handle_t font_handle = skb_font_collection_add_font(
		font_collection, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL);
	ENSURE(font_handle != 0);

	skb_attribute_t attributes[] = {
		skb_attribute_make_font_size(15.f),
	};
	skb_layout_params_t layout_params = {
		.font_collection = font_collection,
		.layout_width = 200.f,
	};
	skb_layout_t* layout = skb_layout_create_utf8(
		temp_alloc, &layout_params, "Skribidi", -1, SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes));
	ENSURE(layout != NULL);

	render_glyph_test_context_t context = {
		.count = 0,
		.valid = true,
		.expected_font = font_handle,
	};
	ENSURE(skb_layout_iterate_render_glyphs(layout, inspect_render_glyph, &context));
	ENSURE(context.valid);
	ENSURE(context.count > 0);

	int32_t stopped_count = 0;
	ENSURE(!skb_layout_iterate_render_glyphs(layout, stop_after_one_render_glyph, &stopped_count));
	ENSURE(stopped_count == 1);

	skb_layout_destroy(layout);
	skb_font_collection_destroy(font_collection);
	skb_temp_alloc_destroy(temp_alloc);
	return 0;
}

static int test_mixed_rtl_glyph_range(void)
{
	skb_temp_alloc_t* temp_alloc = skb_temp_alloc_create(1024);
	skb_font_collection_t* font_collection = skb_font_collection_create();
	ENSURE(temp_alloc != NULL);
	ENSURE(font_collection != NULL);
	skb_font_handle_t font_handle = skb_font_collection_add_font(
		font_collection, "data/IBMPlexSansArabic-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL);
	ENSURE(font_handle != 0);

	skb_attribute_t attributes[] = {
		skb_attribute_make_font_size(15.f),
	};
	skb_layout_params_t layout_params = {
		.font_collection = font_collection,
		.layout_width = 300.f,
	};
	skb_layout_t* layout = skb_layout_create_utf8(
		temp_alloc, &layout_params, "مرحبا שלום", -1,
		SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes));
	ENSURE(layout != NULL);

	// The glyph array is visual order while clusters are logical order. A
	// mixed RTL line must still expose every shaped glyph to render iteration,
	// including missing-glyph placeholders from the deliberately Arabic-only
	// test font.
	int32_t rendered_glyph_count = 0;
	ENSURE(skb_layout_iterate_render_glyphs(layout, count_render_glyphs, &rendered_glyph_count));
	ENSURE(rendered_glyph_count == skb_layout_get_glyphs_count(layout));

	skb_layout_destroy(layout);
	skb_font_collection_destroy(font_collection);
	skb_temp_alloc_destroy(temp_alloc);
	return 0;
}

static int test_caret_pos(void)
{
	skb_temp_alloc_t* temp_alloc = skb_temp_alloc_create(1024);
	ENSURE(temp_alloc != NULL);

	skb_font_collection_t* font_collection = skb_font_collection_create();
	skb_font_handle_t font_handle = skb_font_collection_add_font(font_collection, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL);
	ENSURE(font_handle);

	{
		skb_attribute_t attributes[] = {
			skb_attribute_make_font_size(15.f),
			skb_attribute_make_text_overflow(SKB_OVERFLOW_ELLIPSIS),
		};

		skb_layout_params_t layout_params = {
			.font_collection = font_collection,
			.layout_width = 0.f,
			.layout_height = 0.f,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes),
		};

		// No lines will be created, because the text is clipped to 0 x 0 rect.
		skb_layout_t* layout = skb_layout_create_utf8(temp_alloc, &layout_params, "moikka\nmoi", -1, (skb_attribute_set_t){0});
		ENSURE(layout != NULL);

		const int32_t line_idx = skb_layout_get_line_index(layout, (skb_text_position_t){ .offset = 6 });
		ENSURE(line_idx == 0);

		skb_layout_destroy(layout);
	}

	{
		skb_attribute_t attributes[] = {
			skb_attribute_make_font_size(15.f),
			skb_attribute_make_text_overflow(SKB_OVERFLOW_ELLIPSIS),
		};

		skb_layout_params_t layout_params = {
			.font_collection = font_collection,
			.layout_width = 45.f,
			.layout_height = 100.f,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes),
		};

		// No lines will be created, because the text is clipped to 0 x 0 rect.
		skb_layout_t* layout = skb_layout_create_utf8(temp_alloc, &layout_params, "moikka\nmoikka\nmoi", -1, (skb_attribute_set_t){0});
		ENSURE(layout != NULL);

		// Should get line 1 even if it is truncated at end.
		const int32_t line_idx = skb_layout_get_line_index(layout, (skb_text_position_t){ .offset = 13 });
		ENSURE(line_idx == 1);

		// Should get cared position on text that is truncated.
		skb_caret_info_t caret_info = skb_layout_get_caret_info_at(layout, (skb_text_position_t){ .offset = 13 });
		ENSURE(caret_info.x > 0.f);

		// Should get cared position on text that is truncated.
		skb_caret_info_t caret_info2 = skb_layout_get_caret_info_at(layout, (skb_text_position_t){ .offset = 100 });
		ENSURE(caret_info2.x > 0.f);

		// Should get cared position on text that is truncated.
		skb_caret_info_t caret_info3 = skb_layout_get_caret_info_at(layout, (skb_text_position_t){ .offset = -100 });
		ENSURE(caret_info3.x == 0.f);

		skb_layout_destroy(layout);
	}


	skb_font_collection_destroy(font_collection);
	skb_temp_alloc_destroy(temp_alloc);

	return 0;
}

static int test_missing_glyph_caret_position(void)
{
	skb_temp_alloc_t* temp_alloc = skb_temp_alloc_create(1024);
	ENSURE(temp_alloc != NULL);
	skb_font_collection_t* fonts = skb_font_collection_create();
	ENSURE(fonts != NULL);
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	skb_attribute_t attributes[] = { skb_attribute_make_font_size(15.f) };
	skb_layout_params_t params = {
		.font_collection = fonts,
		.layout_width = 200.f,
		.layout_height = 100.f,
		.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes),
	};
	// The font has no emoji glyph. Its insertion position must still stay
	// between the surrounding characters instead of returning the line origin.
	skb_layout_t* layout = skb_layout_create_utf8(temp_alloc, &params, "abc🙂def", -1, (skb_attribute_set_t){0});
	ENSURE(layout != NULL);
	const skb_caret_info_t before = skb_layout_get_caret_info_at(layout, (skb_text_position_t){ .offset = 2 });
	const skb_caret_info_t missing = skb_layout_get_caret_info_at(layout, (skb_text_position_t){ .offset = 3 });
	const skb_caret_info_t after = skb_layout_get_caret_info_at(layout, (skb_text_position_t){ .offset = 4 });
	ENSURE(before.x > 0.f);
	ENSURE(missing.x >= before.x);
	ENSURE(missing.x <= after.x);
	skb_layout_destroy(layout);
	skb_font_collection_destroy(fonts);
	skb_temp_alloc_destroy(temp_alloc);
	return 0;
}

static int test_word_start_at_document_start(void)
{
	skb_temp_alloc_t* temp_alloc = skb_temp_alloc_create(1024);
	ENSURE(temp_alloc != NULL);

	skb_font_collection_t* font_collection = skb_font_collection_create();
	ENSURE(font_collection != NULL);
	skb_font_handle_t font_handle = skb_font_collection_add_font(font_collection, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL);
	ENSURE(font_handle);

	skb_attribute_t attributes[] = {
		skb_attribute_make_font_size(15.f),
	};
	skb_layout_params_t layout_params = {
		.font_collection = font_collection,
		.layout_width = 200.f,
		.layout_height = 100.f,
		.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes),
	};

	skb_layout_t* layout = skb_layout_create_utf8(temp_alloc, &layout_params, "Hello world", -1, (skb_attribute_set_t){0});
	ENSURE(layout != NULL);

	skb_text_position_t word_start = skb_layout_get_word_start_at(layout, (skb_text_position_t){
		.offset = 0,
		.affinity = SKB_AFFINITY_SOL,
	});
	ENSURE(word_start.offset == 0);

	skb_layout_destroy(layout);
	skb_font_collection_destroy(font_collection);
	skb_temp_alloc_destroy(temp_alloc);

	return 0;
}

// A wrapped word must not rescan its entire suffix for every visual line.
static int test_long_wrapped_word(void)
{
	const int32_t count = 1024 * 1024;
	char* text = malloc((size_t)count + 5);
	ENSURE(text != NULL);
	memset(text, 'a', (size_t)count);
	memcpy(text + count, " \nb", 4);
	skb_temp_alloc_t* temp = skb_temp_alloc_create(1024);
	skb_font_collection_t* fonts = skb_font_collection_create();
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	const skb_attribute_t attributes[] = {
		skb_attribute_make_font_size(15.f),
		skb_attribute_make_text_wrap(SKB_WRAP_WORD_CHAR),
	};
	const skb_layout_params_t params = {
		.font_collection = fonts,
		.layout_width = 200.f,
		.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attributes),
	};
	const clock_t started = clock();
	skb_layout_t* layout = skb_layout_create_utf8(temp, &params, text, -1, (skb_attribute_set_t){0});
	ENSURE(layout != NULL);
	printf("long wrapped word: %.3f CPU seconds\n", (double)(clock() - started) / CLOCKS_PER_SEC);
	const int32_t lines_count = skb_layout_get_lines_count(layout);
	const skb_layout_line_t* lines = skb_layout_get_lines(layout);
	ENSURE(lines_count > 1000);
	int32_t end = 0;
	for (int32_t i = 0; i < lines_count; i++) {
		ENSURE(lines[i].text_range.start == end);
		ENSURE(lines[i].text_range.end >= end);
		end = lines[i].text_range.end;
		ENSURE(lines[i].bounds.width <= 200.01f);
	}
	ENSURE(end == count + 3);
	// A request for a middle visual line must not visit the million-glyph tail.
	const int32_t middle = lines_count / 2;
	const skb_layout_run_t* runs = skb_layout_get_layout_runs(layout);
	int32_t expected = 0;
	for (int32_t i = lines[middle].layout_run_range.start; i < lines[middle].layout_run_range.end; i++)
		expected += runs[i].glyph_range.end - runs[i].glyph_range.start;
	int32_t visited = 0;
	ENSURE(skb_layout_iterate_render_glyphs_range(layout, (skb_range_t){middle, middle + 1}, count_render_glyphs, &visited));
	ENSURE(visited == expected && visited > 0 && visited < 100);
	visited = 0;
	ENSURE(skb_layout_iterate_render_glyphs_range(layout, (skb_range_t){middle, middle}, count_render_glyphs, &visited));
	ENSURE(visited == 0);
	ENSURE(!skb_layout_iterate_render_glyphs_range(layout, (skb_range_t){-1, 1}, count_render_glyphs, &visited));
	ENSURE(!skb_layout_iterate_render_glyphs_range(layout, (skb_range_t){0, lines_count + 1}, count_render_glyphs, &visited));
	ENSURE(!skb_layout_iterate_render_glyphs_range(layout, (skb_range_t){middle + 1, middle}, count_render_glyphs, &visited));
	ENSURE(!skb_layout_iterate_render_glyphs_range(layout, (skb_range_t){middle, middle + 1}, stop_after_one_render_glyph, &visited));
	ENSURE(visited == 1);

	skb_layout_destroy(layout);
	skb_font_collection_destroy(fonts);
	skb_temp_alloc_destroy(temp);
	free(text);
	return 0;
}

static int test_indexed_changed_wrap(void)
{
	skb_temp_alloc_t* temp = skb_temp_alloc_create(1024);
	skb_font_collection_t* fonts = skb_font_collection_create();
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	for (int truncation = 0; truncation < 2; ++truncation) {
		const skb_attribute_t attrs[] = {
			skb_attribute_make_font_size(15.f),
			skb_attribute_make_text_wrap(SKB_WRAP_WORD_CHAR),
			skb_attribute_make_text_overflow(truncation ? SKB_OVERFLOW_ELLIPSIS : SKB_OVERFLOW_NONE),
		};
		skb_layout_params_t params = {
			.font_collection = fonts, .layout_width = 143.f, .layout_height = 100000.f,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs),
		};
		char text[160];
		memset(text, 'b', 128); text[128] = 0;
		skb_layout_t* original = skb_layout_create_utf8(temp, &params, text, -1, (skb_attribute_set_t){0});
		ENSURE(original);
		ENSURE(!skb_layout_create_ascii_edit(original, temp, 32, 33, "\xc3\xa9", 2));
		ENSURE(!skb_layout_create_ascii_edit(original, temp, 32, 33, "\n", 1));
		const skb__shape_block_t* prefix = original->shape_block;
		skb_layout_t* edited = skb_layout_create_ascii_edit(original, temp, 32, 33, "wwwwwwww", 8);
		ENSURE(edited);
		ENSURE((edited->shape_pieces_count > 0) == !truncation);
		if (!truncation) {
			ENSURE(edited->shape_pieces[0].block == prefix);
			ENSURE(!edited->text && !edited->text_props && !edited->glyphs && !edited->clusters);
		}
		bool moved = edited->lines_count != original->lines_count;
		for (int row = 0; row + 1 < original->lines_count && row + 1 < edited->lines_count; ++row)
			moved |= edited->lines[row].text_range.end != original->lines[row].text_range.end;
		ENSURE(moved);
		skb_layout_destroy(original);
		memmove(text + 40, text + 33, 96);
		memcpy(text + 32, "wwwwwwww", 8);
		skb_layout_t* fresh = skb_layout_create_utf8(temp, &params, text, -1, (skb_attribute_set_t){0});
		ENSURE(fresh && edited->text_count == 135 && edited->lines_count == fresh->lines_count);
		for (int i = 0; i < 135; ++i) {
			const skb_glyph_t a = skb_layout_get_glyph_at(edited, i);
			const skb_glyph_t b = skb_layout_get_glyph_at(fresh, i);
			ENSURE(a.gid == b.gid && a.cluster_idx == b.cluster_idx && a.advance_x == b.advance_x);
			ENSURE(fabsf(a.offset_x - b.offset_x) < .001f && fabsf(a.offset_y - b.offset_y) < .001f);
		}
		if (!truncation)
			ENSURE(!edited->shape_cache->text && !edited->shape_cache->properties &&
				!edited->shape_cache->glyphs && !edited->shape_cache->clusters);
		skb_layout_destroy(edited);
		skb_layout_destroy(fresh);
	}
	skb_font_collection_destroy(fonts);
	skb_temp_alloc_destroy(temp);
	return 0;
}

static int test_incremental_row_work(void)
{
	skb_temp_alloc_t* temp = skb_temp_alloc_create(1024);
	skb_font_collection_t* fonts = skb_font_collection_create();
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	const skb_attribute_t attrs[] = {skb_attribute_make_font_size(15.f), skb_attribute_make_text_wrap(SKB_WRAP_WORD_CHAR)};
	skb_layout_params_t params = {.font_collection = fonts, .layout_width = 43.f,
		.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs)};
	char text[4113]; memset(text, 'b', 4096); text[4096] = 0; text[260] = 'w';
	skb_layout_t* original = skb_layout_create_utf8(temp, &params, text, -1, (skb_attribute_set_t){0});
	ENSURE(original);
	skb_layout_t* edited = skb_layout_create_ascii_edit(original, temp, 256, 264, "wbbb\nbbb", 8);
	ENSURE(!edited); // Control characters remain outside the guarded ASCII contract.
	// Printable ASCII with spaces is supported and matches a fresh layout exactly.
	skb_layout_t* spaced = skb_layout_create_ascii_edit(original, temp, 256, 264, "wbbb bbb", 8);
	ENSURE(spaced && !spaced->ascii_no_line_breaks);
	{
		char spaced_text[4113];
		memcpy(spaced_text, text, 4097);
		memcpy(spaced_text + 256, "wbbb bbb", 8);
		skb_layout_t* spaced_fresh = skb_layout_create_utf8(temp, &params, spaced_text, -1, (skb_attribute_set_t){0});
		ENSURE(spaced_fresh && spaced->lines_count == spaced_fresh->lines_count);
		for (int i = 0; i < 4096; ++i) {
			const skb_glyph_t a = skb_layout_get_glyph_at(spaced, i), b = skb_layout_get_glyph_at(spaced_fresh, i);
			ENSURE(a.gid == b.gid && fabsf(a.offset_x - b.offset_x) < .001f && fabsf(a.offset_y - b.offset_y) < .001f);
		}
		skb_layout_destroy(spaced_fresh);
	}
	skb_layout_destroy(spaced);
	edited = skb_layout_create_ascii_edit(original, temp, 256, 264, "wbbbbbbb", 8);
	ENSURE(edited);
	// The equal-length exchange recovers the unchanged suffix boundary.
	memcpy(text + 256, "wbbbbbbb", 8);
	skb_layout_t* fresh = skb_layout_create_utf8(temp, &params, text, -1, (skb_attribute_set_t){0});
	ENSURE(fresh && edited->lines_count == fresh->lines_count);
	ENSURE(edited->reused_prefix_rows > 0 && edited->reused_suffix_rows > 0);
	ENSURE(edited->reflowed_rows < 20 && edited->reflow_measured_clusters < 256);
	printf("incremental rows: %d prefix, %d reflowed, %d suffix, %llu measured clusters\n",
		edited->reused_prefix_rows, edited->reflowed_rows, edited->reused_suffix_rows,
		(unsigned long long)edited->reflow_measured_clusters);
	for (int i = 0; i < 4096; ++i) {
		const skb_glyph_t a = skb_layout_get_glyph_at(edited, i), b = skb_layout_get_glyph_at(fresh, i);
		ENSURE(a.gid == b.gid && fabsf(a.offset_x - b.offset_x) < .001f && fabsf(a.offset_y - b.offset_y) < .001f);
	}
	// Lookup keeps the original linear semantics at every offset and boundary.
	for (int offset = -1; offset <= 4097; ++offset) {
		int expected_row = 0;
		for (int row = fresh->lines_count - 1; row >= 0; --row) {
			if (fresh->lines[row].text_range.start <= offset) { expected_row = row; break; }
		}
		ENSURE(skb_layout_get_line_index(edited, (skb_text_position_t){.offset = offset}) == expected_row);
	}
	// A row-count change must not claim convergence at the old vertical positions.
	skb_layout_t* tail = skb_layout_create_ascii_edit(original, temp, 2048, 2048, "wwwwwwww", 8);
	ENSURE(tail && tail->reused_prefix_rows > 0 && tail->reused_suffix_rows == 0);
	memset(text, 'b', 4096); text[4096] = 0; text[260] = 'w';
	memmove(text + 2056, text + 2048, 2049); memcpy(text + 2048, "wwwwwwww", 8);
	skb_layout_t* tail_fresh = skb_layout_create_utf8(temp, &params, text, -1, (skb_attribute_set_t){0});
	ENSURE(tail_fresh && tail->lines_count == tail_fresh->lines_count);
	for (int i = 0; i < 4104; ++i) {
		const skb_glyph_t a = skb_layout_get_glyph_at(tail, i), b = skb_layout_get_glyph_at(tail_fresh, i);
		ENSURE(a.gid == b.gid && fabsf(a.offset_x - b.offset_x) < .001f && fabsf(a.offset_y - b.offset_y) < .001f);
	}
	skb_layout_destroy(tail); skb_layout_destroy(tail_fresh);
	ENSURE(original->ascii_shape_valid && original->ascii_rows_valid);
	skb_layout_set_utf8(original, temp, &params, "UPPERCASE $19.99", -1, (skb_attribute_set_t){0});
	ENSURE(original->ascii_shape_valid && original->ascii_rows_valid && !original->ascii_no_line_breaks);
	{
		skb_layout_t* edited_ascii = skb_layout_create_ascii_edit(original, temp, 10, 16, "#00802", 6);
		skb_layout_t* fresh_ascii = skb_layout_create_utf8(temp, &params, "UPPERCASE #00802", -1, (skb_attribute_set_t){0});
		ENSURE(edited_ascii && fresh_ascii && edited_ascii->lines_count == fresh_ascii->lines_count);
		for (int i = 0; i < fresh_ascii->text_count; ++i) {
			const skb_glyph_t a = skb_layout_get_glyph_at(edited_ascii, i), b = skb_layout_get_glyph_at(fresh_ascii, i);
			ENSURE(a.gid == b.gid && fabsf(a.offset_x - b.offset_x) < .001f && fabsf(a.offset_y - b.offset_y) < .001f);
		}
		skb_layout_destroy(edited_ascii);
		skb_layout_destroy(fresh_ascii);
	}
	skb_layout_set_utf8(original, temp, &params, "LINE1\nLINE2", -1, (skb_attribute_set_t){0});
	ENSURE(!original->ascii_shape_valid && !original->ascii_rows_valid);
	ENSURE(!skb_layout_create_ascii_edit(original, temp, 5, 6, "b", 1)); // Merging all paragraphs spans full layout -> falls back to NULL.
	{
		skb_layout_t* ml_edited = skb_layout_create_ascii_edit(original, temp, 0, 1, "b", 1);
		skb_layout_t* ml_fresh = skb_layout_create_utf8(temp, &params, "bINE1\nLINE2", -1, (skb_attribute_set_t){0});
		ENSURE(ml_edited && ml_fresh && ml_edited->lines_count == ml_fresh->lines_count);
		for (int i = 0; i < ml_fresh->glyphs_count; ++i) {
			const skb_glyph_t a = skb_layout_get_glyph_at(ml_edited, i), b = skb_layout_get_glyph_at(ml_fresh, i);
			ENSURE(a.gid == b.gid && a.cluster_idx == b.cluster_idx &&
				fabsf(a.offset_x - b.offset_x) < .001f && fabsf(a.offset_y - b.offset_y) < .001f);
		}
		skb_layout_destroy(ml_edited);
		skb_layout_destroy(ml_fresh);
	}
	skb_layout_destroy(original); skb_layout_destroy(edited); skb_layout_destroy(fresh);
	skb_font_collection_destroy(fonts); skb_temp_alloc_destroy(temp);
	return 0;
}

static int test_shared_rows(void)
{
	skb_temp_alloc_t* temp = skb_temp_alloc_create(1024);
	skb_font_collection_t* fonts = skb_font_collection_create();
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexMono-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	const skb_attribute_t attrs[] = {skb_attribute_make_font_size(15.f), skb_attribute_make_text_wrap(SKB_WRAP_WORD_CHAR)};
	skb_layout_params_t params = {.font_collection = fonts, .layout_width = 43.f,
		.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs)};
	char text[4097]; memset(text, 'a', 4096); text[4096] = 0;
	skb_layout_t* original = skb_layout_create_utf8(temp, &params, text, -1, (skb_attribute_set_t){0});
	skb_layout_t* edited = skb_layout_create_ascii_edit(original, temp, 256, 257, "w", 1);
	ENSURE(edited && edited->row_pieces_count > 0);
	ENSURE(!edited->lines && !edited->layout_runs);
	ENSURE(edited->row_pieces[0].block == original->row_block);
	ENSURE(edited->row_pieces[edited->row_pieces_count - 1].block == original->row_block);
	ENSURE(!edited->row_cache->lines && !edited->row_cache->runs);
	skb_layout_add_ellipsis_to_last_line(original);
	skb_layout_set_utf8(original, temp, &params, "UPPERCASE", -1, (skb_attribute_set_t){0});
	skb_layout_destroy(original);
	skb_layout_t* child = skb_layout_create_ascii_edit(edited, temp, 512, 513, "c", 1);
	ENSURE(child && !child->lines && !child->layout_runs);
	skb_layout_add_ellipsis_to_last_line(edited);
	skb_layout_destroy(edited);
	text[256] = 'w'; text[512] = 'c';
	skb_layout_t* fresh = skb_layout_create_utf8(temp, &params, text, -1, (skb_attribute_set_t){0});
	ENSURE(fresh && child->lines_count == fresh->lines_count);
	for (int row = 0; row < fresh->lines_count; ++row) {
		const skb_layout_line_t a = skb_layout_get_line_at(child, row), b = skb_layout_get_line_at(fresh, row);
		ENSURE(a.text_range.start == b.text_range.start && a.text_range.end == b.text_range.end);
		ENSURE(a.baseline == b.baseline && a.bounds.x == b.bounds.x && a.bounds.y == b.bounds.y);
		ENSURE(a.culling_bounds.x == b.culling_bounds.x && a.culling_bounds.width == b.culling_bounds.width);
		const skb_layout_run_t x = skb_layout_get_layout_run_at(child, row), y = skb_layout_get_layout_run_at(fresh, row);
		ENSURE(x.glyph_range.start == y.glyph_range.start && x.glyph_range.end == y.glyph_range.end);
	}
	for (int i = 0; i < 4096; ++i) {
		const skb_glyph_t a = skb_layout_get_glyph_at(child, i), b = skb_layout_get_glyph_at(fresh, i);
		ENSURE(a.gid == b.gid && a.offset_x == b.offset_x && a.offset_y == b.offset_y);
	}
	ENSURE(!child->row_cache->lines && !child->row_cache->runs);
	const skb_layout_line_t* lines = skb_layout_get_lines(child);
	const skb_layout_run_t* runs = skb_layout_get_layout_runs(child);
	ENSURE(lines && runs && child->row_cache->lines && child->row_cache->runs);
	ENSURE(!child->lines && !child->layout_runs);
	ENSURE(lines[512 / 4].text_range.start == skb_layout_get_line_at(child, 512 / 4).text_range.start);
	skb_layout_destroy(child); skb_layout_destroy(fresh);
	skb_font_collection_destroy(fonts); skb_temp_alloc_destroy(temp);
	return 0;
}

static int test_empty_final_line_hit_test(void)
{
	skb_temp_alloc_t* temp = skb_temp_alloc_create(1024);
	skb_font_collection_t* fonts = skb_font_collection_create();
	ENSURE(temp && fonts);
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	skb_layout_params_t params = { .font_collection = fonts, .layout_width = 200.f };
	const char* values[] = { "", "\n", "abc\n", "abc\n\n" };
	for (int i = 0; i < 4; ++i) {
		skb_layout_t* layout = skb_layout_create_utf8(temp, &params, values[i], -1, (skb_attribute_set_t){0});
		ENSURE(layout);
		const int count = skb_layout_get_text_count(layout);
		const int rows = skb_layout_get_lines_count(layout);
		const float xs[] = { -100.f, 0.f, 100.f };
		for (int x = 0; x < 3; ++x) {
			skb_text_position_t hit = rows > 0
				? skb_layout_hit_test_at_line(layout, SKB_MOVEMENT_CARET, rows - 1, xs[x])
				: skb_layout_hit_test(layout, SKB_MOVEMENT_CARET, xs[x], 0.f);
			ENSURE(skb_layout_get_offset_from_text_position(layout, hit) == count);
		}
		skb_layout_destroy(layout);
	}
	skb_font_collection_destroy(fonts);
	skb_temp_alloc_destroy(temp);
	return 0;
}

static int verify_layouts_match(const skb_layout_t* a, const skb_layout_t* b)
{
	ENSURE(a && b);
	ENSURE(a->text_count == b->text_count);
	ENSURE(a->shaping_runs_count == b->shaping_runs_count);
	ENSURE(a->clusters_count == b->clusters_count);
	ENSURE(a->glyphs_count == b->glyphs_count);
	ENSURE(a->layout_runs_count == b->layout_runs_count);
	ENSURE(a->lines_count == b->lines_count);
	ENSURE(a->decorations_count == b->decorations_count);
	ENSURE(a->flags == b->flags);
	ENSURE(a->resolved_direction == b->resolved_direction);
	ENSURE(fabsf(a->advance_y - b->advance_y) < .001f);
	ENSURE(fabsf(a->bounds.x - b->bounds.x) < .001f && fabsf(a->bounds.y - b->bounds.y) < .001f);
	ENSURE(fabsf(a->bounds.width - b->bounds.width) < .001f && fabsf(a->bounds.height - b->bounds.height) < .001f);

	for (int32_t i = 0; i < a->text_count; ++i) {
		ENSURE(a->text[i] == b->text[i]);
		ENSURE(a->text_props[i].flags == b->text_props[i].flags);
		ENSURE(a->text_props[i].script == b->text_props[i].script);
	}
	for (int32_t i = 0; i < a->shaping_runs_count; ++i) {
		const skb__shaping_run_t* ra = &a->shaping_runs[i];
		const skb__shaping_run_t* rb = &b->shaping_runs[i];
		ENSURE(ra->text_range.start == rb->text_range.start && ra->text_range.end == rb->text_range.end);
		ENSURE(ra->glyph_range.start == rb->glyph_range.start && ra->glyph_range.end == rb->glyph_range.end);
		ENSURE(ra->cluster_range.start == rb->cluster_range.start && ra->cluster_range.end == rb->cluster_range.end);
		ENSURE(ra->font_handle == rb->font_handle && ra->script == rb->script && ra->direction == rb->direction);
	}
	for (int32_t i = 0; i < a->clusters_count; ++i) {
		ENSURE(a->clusters[i].text_offset == b->clusters[i].text_offset);
		ENSURE(a->clusters[i].text_count == b->clusters[i].text_count);
		ENSURE(a->clusters[i].glyphs_offset == b->clusters[i].glyphs_offset);
		ENSURE(a->clusters[i].glyphs_count == b->clusters[i].glyphs_count);
	}
	for (int32_t i = 0; i < a->glyphs_count; ++i) {
		const skb_glyph_t ga = skb_layout_get_glyph_at(a, i);
		const skb_glyph_t gb = skb_layout_get_glyph_at(b, i);
		ENSURE(ga.gid == gb.gid && ga.cluster_idx == gb.cluster_idx);
		ENSURE(fabsf(ga.advance_x - gb.advance_x) < .001f);
		ENSURE(fabsf(ga.offset_x - gb.offset_x) < .001f && fabsf(ga.offset_y - gb.offset_y) < .001f);
	}
	if (a->params.flags & SKB_LAYOUT_PARAMS_KEEP_SHAPE) {
		ENSURE(a->shaped_glyphs_count == b->shaped_glyphs_count && a->shaped_clusters_count == b->shaped_clusters_count);
		for (int32_t i = 0; i < a->shaped_glyphs_count; ++i) {
			ENSURE(a->shaped_glyphs[i].gid == b->shaped_glyphs[i].gid);
			ENSURE(a->shaped_glyphs[i].cluster_idx == b->shaped_glyphs[i].cluster_idx);
			ENSURE(fabsf(a->shaped_glyphs[i].advance_x - b->shaped_glyphs[i].advance_x) < .001f);
			ENSURE(fabsf(a->shaped_glyphs[i].offset_x - b->shaped_glyphs[i].offset_x) < .001f);
			ENSURE(fabsf(a->shaped_glyphs[i].offset_y - b->shaped_glyphs[i].offset_y) < .001f);
		}
	}
	for (int32_t i = 0; i < a->layout_runs_count; ++i) {
		const skb_layout_run_t ra = skb_layout_get_layout_run_at(a, i);
		const skb_layout_run_t rb = skb_layout_get_layout_run_at(b, i);
		ENSURE(ra.glyph_range.start == rb.glyph_range.start && ra.glyph_range.end == rb.glyph_range.end);
		ENSURE(ra.cluster_range.start == rb.cluster_range.start && ra.cluster_range.end == rb.cluster_range.end);
		ENSURE(ra.type == rb.type && ra.direction == rb.direction && ra.script == rb.script && ra.bidi_level == rb.bidi_level);
		ENSURE(ra.flags == rb.flags && ra.font_handle == rb.font_handle);
		ENSURE(fabsf(ra.ref_baseline - rb.ref_baseline) < .001f);
		ENSURE(fabsf(ra.bounds.x - rb.bounds.x) < .001f && fabsf(ra.bounds.y - rb.bounds.y) < .001f);
		ENSURE(fabsf(ra.bounds.width - rb.bounds.width) < .001f && fabsf(ra.bounds.height - rb.bounds.height) < .001f);
	}
	for (int32_t i = 0; i < a->lines_count; ++i) {
		const skb_layout_line_t la = skb_layout_get_line_at(a, i);
		const skb_layout_line_t lb = skb_layout_get_line_at(b, i);
		ENSURE(la.text_range.start == lb.text_range.start && la.text_range.end == lb.text_range.end);
		ENSURE(la.layout_run_range.start == lb.layout_run_range.start && la.layout_run_range.end == lb.layout_run_range.end);
		ENSURE(la.last_grapheme_offset == lb.last_grapheme_offset && la.flags == lb.flags);
		ENSURE(fabsf(la.ascender - lb.ascender) < .001f && fabsf(la.descender - lb.descender) < .001f);
		ENSURE(fabsf(la.baseline - lb.baseline) < .001f);
		ENSURE(fabsf(la.bounds.x - lb.bounds.x) < .001f && fabsf(la.bounds.y - lb.bounds.y) < .001f);
		ENSURE(fabsf(la.bounds.width - lb.bounds.width) < .001f && fabsf(la.bounds.height - lb.bounds.height) < .001f);
		ENSURE(fabsf(la.culling_bounds.x - lb.culling_bounds.x) < .001f && fabsf(la.culling_bounds.y - lb.culling_bounds.y) < .001f);
		ENSURE(fabsf(la.culling_bounds.width - lb.culling_bounds.width) < .001f && fabsf(la.culling_bounds.height - lb.culling_bounds.height) < .001f);
		ENSURE(fabsf(la.common_glyph_bounds.x - lb.common_glyph_bounds.x) < .001f && fabsf(la.common_glyph_bounds.y - lb.common_glyph_bounds.y) < .001f);
		ENSURE(fabsf(la.common_glyph_bounds.width - lb.common_glyph_bounds.width) < .001f && fabsf(la.common_glyph_bounds.height - lb.common_glyph_bounds.height) < .001f);
	}
	return 0;
}

static int test_multiline_ascii_edit(void)
{
	skb_temp_alloc_t* temp = skb_temp_alloc_create(4096);
	skb_font_collection_t* fonts = skb_font_collection_create();
	ENSURE(temp && fonts);
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));

	// Build a 64-line document with an empty line in the middle.
	char doc[4096];
	int32_t doc_len = 0;
	int32_t para_offsets[64];
	for (int32_t p = 0; p < 64; ++p) {
		para_offsets[p] = doc_len;
		if (p == 10) {
			doc[doc_len++] = '\n'; // Empty paragraph
		} else {
			int n = snprintf(doc + doc_len, sizeof(doc) - (size_t)doc_len,
				"line %02d: the quick brown fox jumps over the lazy dog%s", p, p < 63 ? "\n" : "");
			ENSURE(n > 0);
			doc_len += n;
		}
	}
	doc[doc_len] = '\0';

	// 1) Bounded width + SKB_WRAP_WORD_CHAR + SKB_LAYOUT_PARAMS_KEEP_SHAPE
	{
		const skb_attribute_t attrs[] = {
			skb_attribute_make_font_size(15.f),
			skb_attribute_make_text_wrap(SKB_WRAP_WORD_CHAR),
		};
		skb_layout_params_t params = {
			.font_collection = fonts,
			.layout_width = 240.f,
			.flags = SKB_LAYOUT_PARAMS_KEEP_SHAPE,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs),
		};

		skb_layout_t* layout = skb_layout_create_utf8(temp, &params, doc, doc_len, (skb_attribute_set_t){0});
		ENSURE(layout);

		// Rejections: unsupported paragraph breaks (\r, U+0085, U+2028, U+2029) and edits spanning 3+ paragraphs.
		const int32_t first_lf = para_offsets[1] - 1;
		const int32_t second_lf = para_offsets[2] - 1;
		ENSURE(doc[first_lf] == '\n' && doc[second_lf] == '\n');
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, 5, 5, "\r", 1));
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, 5, 5, "\xc2\x85", 2));
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, 5, 5, "\xe2\x80\xa8", 3));
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, 5, 5, "\xe2\x80\xa9", 3));
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, first_lf, second_lf + 1, "x", 1));

		// Test edits across first paragraph, empty paragraph, middle paragraph (wrap change!), last paragraph,
		// Enter / newline insertion (splitting 1 para into 2+), and Backspace / newline deletion (merging 2 paras).
		struct { int32_t start, end; const char* rep; } cases[] = {
			{ 0, 0, "PREFIX " },                                      // insert at start of para 0
			{ para_offsets[10], para_offsets[10], "filled" },         // insert into empty para 10
			{ para_offsets[32] + 9, para_offsets[32] + 9, "wwwwwwwwwwwwwwwwwwwwwwwwwwwwwwww" }, // add wrapped line (shifts suffix Y!)
			{ para_offsets[32] + 9, para_offsets[32] + 40, "" },      // delete inside middle para (removes wrapped line!)
			{ doc_len, doc_len, "!" },                                // append to last para (no trailing '\n')
			{ 0, 0, "\n" },                                           // Enter at start of para 0
			{ 5, 5, "\n" },                                           // Enter in middle of para 0
			{ first_lf, first_lf, "\n" },                             // Enter at end of para 0 (before '\n')
			{ para_offsets[10], para_offsets[10], "\n" },             // Enter inside empty para 10
			{ para_offsets[32] + 5, para_offsets[32] + 8, "A\nB\nC" }, // multi-newline replacement in middle para
			{ doc_len, doc_len, "\n" },                               // Enter at end of last para (adds empty trailing line)
			{ first_lf, first_lf + 1, "" },                           // Backspace merging para 0 and para 1
			{ first_lf - 1, first_lf + 2, "x" },                      // replace across '\n' merging para 0 and para 1
			{ para_offsets[10], para_offsets[10] + 1, "" },           // delete empty para 10
			{ para_offsets[63] - 1, para_offsets[63], "" },           // Backspace merging last two paras
		};

		for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
			const int32_t rep_len = (int32_t)strlen(cases[c].rep);
			skb_layout_t* edited = skb_layout_create_ascii_edit(layout, temp, cases[c].start, cases[c].end, cases[c].rep, rep_len);
			ENSURE(edited);

			char expected[4300];
			const int32_t tail_len = doc_len - cases[c].end;
			memcpy(expected, doc, (size_t)cases[c].start);
			memcpy(expected + cases[c].start, cases[c].rep, (size_t)rep_len);
			memcpy(expected + cases[c].start + rep_len, doc + cases[c].end, (size_t)tail_len);
			const int32_t expected_len = cases[c].start + rep_len + tail_len;
			expected[expected_len] = '\0';

			skb_layout_t* fresh = skb_layout_create_utf8(temp, &params, expected, expected_len, (skb_attribute_set_t){0});
			ENSURE(verify_layouts_match(edited, fresh) == 0);
			skb_layout_destroy(edited);
			skb_layout_destroy(fresh);
		}
		skb_layout_destroy(layout);
	}

	// 2) Trailing '\n' document + unbounded width (SKB_SIZE_AUTO) + chained edits
	{
		const skb_attribute_t attrs[] = {
			skb_attribute_make_font_size(14.f),
		};
		skb_layout_params_t params = {
			.font_collection = fonts,
			.layout_width = SKB_SIZE_AUTO,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs),
		};
		const char* init = "alpha\nbeta\ngamma\n";
		const int32_t init_len = (int32_t)strlen(init);
		skb_layout_t* l0 = skb_layout_create_utf8(temp, &params, init, -1, (skb_attribute_set_t){0});
		ENSURE(l0);
		// Appending text after trailing '\n' creates a new paragraph on the empty final line.
		{
			skb_layout_t* la = skb_layout_create_ascii_edit(l0, temp, init_len, init_len, "x", 1);
			skb_layout_t* fa = skb_layout_create_utf8(temp, &params, "alpha\nbeta\ngamma\nx", -1, (skb_attribute_set_t){0});
			ENSURE(verify_layouts_match(la, fa) == 0);
			skb_layout_destroy(la);
			skb_layout_destroy(fa);
		}
		// Enter at end of trailing-'\n' document, then Backspace to delete the empty final paragraph.
		{
			skb_layout_t* le = skb_layout_create_ascii_edit(l0, temp, init_len, init_len, "\n", 1);
			skb_layout_t* fe = skb_layout_create_utf8(temp, &params, "alpha\nbeta\ngamma\n\n", -1, (skb_attribute_set_t){0});
			ENSURE(verify_layouts_match(le, fe) == 0);
			skb_layout_t* lb = skb_layout_create_ascii_edit(le, temp, init_len, init_len + 1, "", 0);
			ENSURE(verify_layouts_match(lb, l0) == 0);
			skb_layout_destroy(le);
			skb_layout_destroy(fe);
			skb_layout_destroy(lb);
		}
		// Delete the trailing '\n' of the document ("gamma\n" -> "gamma").
		{
			skb_layout_t* ld = skb_layout_create_ascii_edit(l0, temp, init_len - 1, init_len, "", 0);
			skb_layout_t* fd = skb_layout_create_utf8(temp, &params, "alpha\nbeta\ngamma", -1, (skb_attribute_set_t){0});
			ENSURE(verify_layouts_match(ld, fd) == 0);
			skb_layout_destroy(ld);
			skb_layout_destroy(fd);
		}
		// Merge first two paragraphs ("alpha\nbeta\ngamma\n" -> "alphabeta\ngamma\n").
		{
			skb_layout_t* lm = skb_layout_create_ascii_edit(l0, temp, 5, 6, "", 0);
			skb_layout_t* fm = skb_layout_create_utf8(temp, &params, "alphabeta\ngamma\n", -1, (skb_attribute_set_t){0});
			ENSURE(verify_layouts_match(lm, fm) == 0);
			skb_layout_destroy(lm);
			skb_layout_destroy(fm);
		}
		// Edit last paragraph ("gamma\n" -> "gamma_long\n"), preserving empty final line.
		skb_layout_t* l1 = skb_layout_create_ascii_edit(l0, temp, 16, 16, "_long", 5);
		skb_layout_t* f1 = skb_layout_create_utf8(temp, &params, "alpha\nbeta\ngamma_long\n", -1, (skb_attribute_set_t){0});
		ENSURE(verify_layouts_match(l1, f1) == 0);
		// Chain a second edit on middle paragraph ("beta\n" -> "\n").
		skb_layout_t* l2 = skb_layout_create_ascii_edit(l1, temp, 6, 10, "", 0);
		skb_layout_t* f2 = skb_layout_create_utf8(temp, &params, "alpha\n\ngamma_long\n", -1, (skb_attribute_set_t){0});
		ENSURE(verify_layouts_match(l2, f2) == 0);
		skb_layout_destroy(l0);
		skb_layout_destroy(l1);
		skb_layout_destroy(f1);
		skb_layout_destroy(l2);
		skb_layout_destroy(f2);
	}

	// 3) Center alignment: unbounded must fall back to NULL, bounded must match fresh exactly.
	{
		const skb_attribute_t attrs[] = {
			skb_attribute_make_font_size(14.f),
			skb_attribute_make_horizontal_align(SKB_ALIGN_CENTER),
		};
		skb_layout_params_t unbounded = {
			.font_collection = fonts,
			.layout_width = SKB_SIZE_AUTO,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs),
		};
		skb_layout_t* u = skb_layout_create_utf8(temp, &unbounded, "short\nlonger line", -1, (skb_attribute_set_t){0});
		ENSURE(u && !skb_layout_create_ascii_edit(u, temp, 0, 0, "very very ", 10));
		skb_layout_destroy(u);

		skb_layout_params_t bounded = unbounded;
		bounded.layout_width = 300.f;
		skb_layout_t* b0 = skb_layout_create_utf8(temp, &bounded, "short\nlonger line", -1, (skb_attribute_set_t){0});
		skb_layout_t* b1 = skb_layout_create_ascii_edit(b0, temp, 0, 0, "very ", 5);
		skb_layout_t* bf = skb_layout_create_utf8(temp, &bounded, "very short\nlonger line", -1, (skb_attribute_set_t){0});
		ENSURE(verify_layouts_match(b1, bf) == 0);
		skb_layout_destroy(b0);
		skb_layout_destroy(b1);
		skb_layout_destroy(bf);
	}

	skb_font_collection_destroy(fonts);
	skb_temp_alloc_destroy(temp);
	return 0;
}

static int32_t utf8_byte_offset_for_cp(const char* utf8, int32_t cp_index)
{
	int32_t byte_off = 0;
	int32_t cp = 0;
	while (utf8[byte_off] != '\0' && cp < cp_index) {
		const unsigned char c = (unsigned char)utf8[byte_off];
		if ((c & 0x80u) == 0)
			byte_off += 1;
		else if ((c & 0xE0u) == 0xC0u)
			byte_off += 2;
		else if ((c & 0xF0u) == 0xE0u)
			byte_off += 3;
		else
			byte_off += 4;
		++cp;
	}
	return byte_off;
}

static int verify_unicode_edit(const skb_layout_t* layout, skb_temp_alloc_t* temp,
	const skb_layout_params_t* params, const char* doc_utf8,
	int32_t cp_start, int32_t cp_end, const char* rep_utf8)
{
	const int32_t rep_bytes = (int32_t)strlen(rep_utf8);
	skb_layout_t* edited = skb_layout_create_ascii_edit(layout, temp, cp_start, cp_end, rep_utf8, rep_bytes);
	// The paragraph edit declines what it cannot prove the same as a full layout (a paragraph whose first characters take
	// their script from the text before it, mixed directions), and the caller lays the text out again. An edit it makes
	// must match a full layout.
	if (!edited)
		return 0;

	const int32_t doc_bytes = (int32_t)strlen(doc_utf8);
	const int32_t start_byte = utf8_byte_offset_for_cp(doc_utf8, cp_start);
	const int32_t end_byte = utf8_byte_offset_for_cp(doc_utf8, cp_end);
	const int32_t tail_bytes = doc_bytes - end_byte;
	char expected[2048];
	ENSURE(start_byte + rep_bytes + tail_bytes < (int32_t)sizeof(expected));
	memcpy(expected, doc_utf8, (size_t)start_byte);
	memcpy(expected + start_byte, rep_utf8, (size_t)rep_bytes);
	memcpy(expected + start_byte + rep_bytes, doc_utf8 + end_byte, (size_t)tail_bytes);
	const int32_t expected_bytes = start_byte + rep_bytes + tail_bytes;
	expected[expected_bytes] = '\0';

	skb_layout_t* fresh = skb_layout_create_utf8(temp, params, expected, expected_bytes, (skb_attribute_set_t){0});
	ENSURE(verify_layouts_match(edited, fresh) == 0);
	skb_layout_destroy(edited);
	skb_layout_destroy(fresh);
	return 0;
}

static int test_multiline_unicode_edit(void)
{
	skb_temp_alloc_t* temp = skb_temp_alloc_create(8192);
	skb_font_collection_t* fonts = skb_font_collection_create();
	ENSURE(temp && fonts);
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSans-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSansJP-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSansHebrew-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	ENSURE(skb_font_collection_add_font(fonts, "data/IBMPlexSansArabic-Regular.ttf", SKB_FONT_FAMILY_DEFAULT, NULL));
	ENSURE(skb_font_collection_add_font(fonts, "data/NotoColorEmoji-Regular.ttf", SKB_FONT_FAMILY_EMOJI, NULL));

	// 1) Multi-script LTR document: accented Latin, CJK, mixed Latin+Hebrew+Emoji, Arabic+Emoji, trailing Emoji
	{
		const skb_attribute_t attrs[] = {
			skb_attribute_make_font_size(15.f),
			skb_attribute_make_text_wrap(SKB_WRAP_WORD_CHAR),
		};
		skb_layout_params_t params = {
			.font_collection = fonts,
			.layout_width = 220.f,
			.flags = SKB_LAYOUT_PARAMS_KEEP_SHAPE,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs),
		};

		const char* p0 = "0 Latin caf\xc3\xa9 r\xc3\xa9sum\xc3\xa9 na\xc3\xafve\n";
		const char* p1 = "1 \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88 \xe6\xbc\xa2\xe5\xad\x97\xe3\x81\xa8\xe3\x81\xb2\xe3\x82\x89\xe3\x81\x8c\xe3\x81\xaa\n";
		const char* p2 = "2 Latin caf\xc3\xa9 \xd7\x90\xd7\x91\xd7\x92 \xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d \xf0\x9f\x9a\x80\xe2\x9c\xa8 mixed long line for wrapping\n";
		const char* p3 = "3 \xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7 hello \xf0\x9f\x8c\x8d\xf0\x9f\x94\xa5\n";
		const char* p4 = "4 \xf0\x9f\x9a\x80\xe2\x9c\xa8 caf\xc3\xa9 r\xc3\xa9sum\xc3\xa9 tail";

		char doc[1024];
		snprintf(doc, sizeof(doc), "%s%s%s%s%s", p0, p1, p2, p3, p4);
		const int32_t cp_p0 = 0;
		const int32_t cp_p1 = cp_p0 + skb_utf8_to_utf32_count(p0, (int32_t)strlen(p0));
		const int32_t cp_p2 = cp_p1 + skb_utf8_to_utf32_count(p1, (int32_t)strlen(p1));
		const int32_t cp_p3 = cp_p2 + skb_utf8_to_utf32_count(p2, (int32_t)strlen(p2));
		const int32_t cp_p4 = cp_p3 + skb_utf8_to_utf32_count(p3, (int32_t)strlen(p3));
		const int32_t cp_end = cp_p4 + skb_utf8_to_utf32_count(p4, (int32_t)strlen(p4));

		skb_layout_t* layout = skb_layout_create_utf8(temp, &params, doc, -1, (skb_attribute_set_t){0});
		ENSURE(layout && layout->text_count == cp_end);
		// Verify multi-shaping-run paragraphs actually exist in this layout.
		ENSURE(layout->shaping_runs_count > 8);

		// Rejections: unsupported paragraph breaks and 3+ paragraph span.
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, cp_p2 + 2, cp_p2 + 2, "\r", 1));
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, cp_p2 + 2, cp_p2 + 2, "\xe2\x80\xa8", 3));
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, cp_p1 - 1, cp_p2, "x", 1));

		// Accented Latin edits (ASCII + UTF-8)
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p0 + 2, cp_p0 + 2, "ASCII ") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p0 + 12, cp_p0 + 12, "\xc3\xa9\xc3\xa0\xc3\xbc") == 0);
		// CJK edits (insert & delete multi-byte chars, wrap change)
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p1 + 5, cp_p1 + 5, "\xe6\x9d\xb1\xe4\xba\xac\xe3\x82\xbf\xe3\x83\xaf\xe3\x83\xbc") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p1 + 2, cp_p1 + 5, "") == 0);
		// Mixed-script paragraph (Latin + Hebrew RTL + Emoji): insert Hebrew, Emoji, Enter, Backspace
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p2 + 13, cp_p2 + 13, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d ") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p2 + 22, cp_p2 + 22, "\xf0\x9f\x94\xa5\xf0\x9f\x8e\x89") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p2 + 21, cp_p2 + 21, "\n") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p2 + 22, cp_p2 + 23, "") == 0); // delete 🚀
		// Merge para 1 (CJK) and para 2 (mixed Latin+Hebrew+Emoji) across '\n'
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p2 - 1, cp_p2, "") == 0);
		// Arabic + Emoji para 3
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p3 + 4, cp_p3 + 4, " \xd8\xb9\xd8\xa7\xd9\x84\xd9\x85") == 0);
		// Append UTF-8 & Enter to final para 4
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_end, cp_end, " caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e \xf0\x9f\x9a\x80") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_end, cp_end, "\n") == 0);

		skb_layout_destroy(layout);
	}

	// 2) Pure RTL Hebrew/Arabic multi-paragraph document (resolved_direction == SKB_DIRECTION_RTL)
	{
		const skb_attribute_t attrs[] = {
			skb_attribute_make_font_size(15.f),
			skb_attribute_make_text_wrap(SKB_WRAP_WORD_CHAR),
		};
		skb_layout_params_t params = {
			.font_collection = fonts,
			.layout_width = 220.f,
			.flags = SKB_LAYOUT_PARAMS_KEEP_SHAPE,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs),
		};

		const char* p0 = "\xd7\x90\xd7\x91\xd7\x92 \xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d \xd7\xa2\xd7\x95\xd7\x9c\xd7\x9d\n";
		const char* p1 = "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7 \xd8\xa8\xd8\xa7\xd9\x84\xd8\xb9\xd8\xa7\xd9\x84\xd9\x85\n";
		const char* p2 = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d \xd7\x9b\xd7\x99\xd7\xaa\xd7\x94 \xd7\x90\n";
		char doc[512];
		snprintf(doc, sizeof(doc), "%s%s%s", p0, p1, p2);
		const int32_t cp_p1 = skb_utf8_to_utf32_count(p0, (int32_t)strlen(p0));
		const int32_t cp_p2 = cp_p1 + skb_utf8_to_utf32_count(p1, (int32_t)strlen(p1));

		skb_layout_t* layout = skb_layout_create_utf8(temp, &params, doc, -1, (skb_attribute_set_t){0});
		ENSURE(layout && layout->resolved_direction == SKB_DIRECTION_RTL);

		ENSURE(verify_unicode_edit(layout, temp, &params, doc, 3, 3, " \xd7\x97\xd7\x93\xd7\xa9") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p1 + 5, cp_p1 + 5, " \xd8\xac\xd9\x85\xd9\x8a\xd9\x84") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p1 + 3, cp_p1 + 3, "\n") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p1 - 1, cp_p1, "") == 0);
		ENSURE(verify_unicode_edit(layout, temp, &params, doc, cp_p2 + 2, cp_p2 + 4, "") == 0);
		// Flipping para 0 resolved_direction from RTL to LTR under SKB_DIRECTION_AUTO must fall back to NULL.
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, 0, 0, "Hello ", 6));

		skb_layout_destroy(layout);
	}

	// 3) Cross-paragraph script inheritance guard: COMMON leading digits after CJK must fall back to NULL
	{
		const skb_attribute_t attrs[] = {
			skb_attribute_make_font_size(15.f),
		};
		skb_layout_params_t params = {
			.font_collection = fonts,
			.layout_width = 220.f,
			.layout_attributes = SKB_ATTRIBUTE_SET_FROM_STATIC_ARRAY(attrs),
		};
		const char* doc = "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\n123 abc\n\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88";
		skb_layout_t* layout = skb_layout_create_utf8(temp, &params, doc, -1, (skb_attribute_set_t){0});
		ENSURE(layout);
		// Offset 4 is '1' (COMMON), which inherited HANI from para 0, whereas isolated "123 abc\n" resolves to LATN.
		ENSURE(!skb_layout_create_ascii_edit(layout, temp, 8, 8, "x", 1));
		skb_layout_destroy(layout);
	}

	skb_font_collection_destroy(fonts);
	skb_temp_alloc_destroy(temp);
	return 0;
}

int layout_tests(void)
{
	RUN_SUBTEST(test_init);
	RUN_SUBTEST(test_empty_final_line_hit_test);
	RUN_SUBTEST(test_indexed_changed_wrap);
	RUN_SUBTEST(test_incremental_row_work);
	RUN_SUBTEST(test_multiline_ascii_edit);
	RUN_SUBTEST(test_multiline_unicode_edit);
	RUN_SUBTEST(test_shared_rows);
	RUN_SUBTEST(test_long_wrapped_word);
	RUN_SUBTEST(test_missing_script);
	RUN_SUBTEST(test_missing_character_fallback);
	RUN_SUBTEST(test_render_glyph_iterator);
	RUN_SUBTEST(test_mixed_rtl_glyph_range);
	RUN_SUBTEST(test_caret_pos);
	RUN_SUBTEST(test_missing_glyph_caret_position);
	RUN_SUBTEST(test_word_start_at_document_start);
	return 0;
}
