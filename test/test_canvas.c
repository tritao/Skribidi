// SPDX-FileCopyrightText: 2025 Mikko Mononen
// SPDX-License-Identifier: MIT

#include "test_macros.h"

#include <string.h>

#include "skribidi/skb_canvas.h"
#include "skribidi/skb_common.h"

static int test_init(void)
{
	skb_temp_alloc_t* temp_alloc = skb_temp_alloc_create(512*1024);
	ENSURE(temp_alloc != NULL);

	skb_image_t image = {
		.width = 100,
		.height = 100,
		.bpp = 4,
	};
	image.buffer = skb_malloc(image.width * image.height * image.bpp);
	image.stride_bytes = image.width * image.bpp;

	skb_canvas_t* canvas = skb_canvas_create(temp_alloc, &image);
	ENSURE(canvas != NULL);

	skb_canvas_destroy(canvas);
	skb_free(image.buffer);
	skb_temp_alloc_destroy(temp_alloc);

	return 0;
}

// Fills a size x size canvas with the image, mapped from top_left to bottom_right, and returns the canvas pixels.
static skb_color_t* fill_with_image(skb_temp_alloc_t* temp_alloc, const skb_image_t* source, int32_t size, skb_vec2_t top_left, skb_vec2_t bottom_right)
{
	skb_image_t target = { .width = size, .height = size, .bpp = 4, .stride_bytes = size * 4 };
	target.buffer = skb_malloc(size * size * 4);
	memset(target.buffer, 0, size * size * 4);

	skb_canvas_t* canvas = skb_canvas_create(temp_alloc, &target);
	skb_canvas_move_to(canvas, skb_vec2_make(0.f, 0.f));
	skb_canvas_line_to(canvas, skb_vec2_make((float)size, 0.f));
	skb_canvas_line_to(canvas, skb_vec2_make((float)size, (float)size));
	skb_canvas_line_to(canvas, skb_vec2_make(0.f, (float)size));
	skb_canvas_close(canvas);
	skb_canvas_fill_image(canvas, source, top_left, bottom_right);
	skb_canvas_destroy(canvas);
	return (skb_color_t*)target.buffer;
}

static bool same_color(skb_color_t a, skb_color_t b, int32_t tolerance)
{
	return skb_absi(a.r - b.r) <= tolerance && skb_absi(a.g - b.g) <= tolerance
		&& skb_absi(a.b - b.b) <= tolerance && skb_absi(a.a - b.a) <= tolerance;
}

static int test_fill_image(void)
{
	skb_temp_alloc_t* temp_alloc = skb_temp_alloc_create(512*1024);

	// Red, green / blue, white, each scaled up to a 4x4 quadrant of an 8x8 canvas.
	skb_color_t quadrants[4] = { skb_rgba(255,0,0,255), skb_rgba(0,255,0,255), skb_rgba(0,0,255,255), skb_rgba(255,255,255,255) };
	const skb_image_t small = { .buffer = (uint8_t*)quadrants, .width = 2, .height = 2, .stride_bytes = 8, .bpp = 4 };

	skb_color_t* pixels = fill_with_image(temp_alloc, &small, 8, skb_vec2_make(0.f, 0.f), skb_vec2_make(8.f, 8.f));
	ENSURE(same_color(pixels[1*8 + 1], quadrants[0], 0));
	ENSURE(same_color(pixels[1*8 + 6], quadrants[1], 0));
	ENSURE(same_color(pixels[6*8 + 1], quadrants[2], 0));
	ENSURE(same_color(pixels[6*8 + 6], quadrants[3], 0));
	skb_free(pixels);

	// Swapped corners mirror the image on both axes.
	pixels = fill_with_image(temp_alloc, &small, 8, skb_vec2_make(8.f, 8.f), skb_vec2_make(0.f, 0.f));
	ENSURE(same_color(pixels[1*8 + 1], quadrants[3], 0));
	ENSURE(same_color(pixels[6*8 + 6], quadrants[0], 0));
	skb_free(pixels);

	// A black and white checkerboard reduced 4x averages to grey instead of picking single texels.
	skb_color_t checker[8*8];
	for (int32_t y = 0; y < 8; y++)
		for (int32_t x = 0; x < 8; x++)
			checker[y*8 + x] = ((x + y) & 1) ? skb_rgba(255,255,255,255) : skb_rgba(0,0,0,255);
	const skb_image_t large = { .buffer = (uint8_t*)checker, .width = 8, .height = 8, .stride_bytes = 32, .bpp = 4 };
	pixels = fill_with_image(temp_alloc, &large, 2, skb_vec2_make(0.f, 0.f), skb_vec2_make(2.f, 2.f));
	for (int32_t i = 0; i < 4; i++)
		ENSURE(same_color(pixels[i], skb_rgba(128,128,128,255), 1));
	skb_free(pixels);

	skb_temp_alloc_destroy(temp_alloc);
	return 0;
}

int canvas_tests(void)
{
	RUN_SUBTEST(test_init);
	RUN_SUBTEST(test_fill_image);
	return 0;
}
