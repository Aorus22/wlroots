#include <math.h>
#include <pixman.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>
#include <wlr/render/pass.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include "render/gles2.h"
#include "util/matrix.h"

// Levels narrower than a few pixels stop contributing anything useful, and a
// huge `passes` value would otherwise make us allocate an unbounded amount of
// textures.
#define BLUR_MAX_PASSES 16

static const GLfloat quad_verts[] = {
	0.0f, 0.0f,
	1.0f, 0.0f,
	0.0f, 1.0f,
	1.0f, 0.0f,
	1.0f, 1.0f,
	0.0f, 1.0f,
};

static const GLfloat identity_matrix[9] = {
	1.0f, 0.0f, 0.0f,
	0.0f, 1.0f, 0.0f,
	0.0f, 0.0f, 1.0f,
};

static void set_proj_matrix(GLint loc, const float proj[9],
		const struct wlr_box *box) {
	float gl_matrix[9];
	wlr_matrix_identity(gl_matrix);
	wlr_matrix_translate(gl_matrix, box->x, box->y);
	wlr_matrix_scale(gl_matrix, box->width, box->height);
	wlr_matrix_multiply(gl_matrix, proj, gl_matrix);
	glUniformMatrix3fv(loc, 1, GL_FALSE, gl_matrix);
}

/*
 * The pass projection uses WL_OUTPUT_TRANSFORM_FLIPPED_180, which maps buffer
 * y = 0 to GL window row 0. Copy coordinates and glScissor boxes therefore use
 * buffer coordinates unchanged.
 */

static bool blur_slot_reserve(struct wlr_gles2_blur_slot *slot, int count) {
	if (count <= slot->levels_capacity) {
		return true;
	}

	struct wlr_gles2_blur_level *down =
		realloc(slot->levels_down, (size_t)count * sizeof(*down));
	if (down == NULL) {
		wlr_log(WLR_ERROR, "Failed to allocate blur levels");
		return false;
	}
	memset(&down[slot->levels_capacity], 0,
		(size_t)(count - slot->levels_capacity) * sizeof(*down));
	slot->levels_down = down;

	struct wlr_gles2_blur_level *up =
		realloc(slot->levels_up, (size_t)count * sizeof(*up));
	if (up == NULL) {
		wlr_log(WLR_ERROR, "Failed to allocate blur levels");
		return false;
	}
	memset(&up[slot->levels_capacity], 0,
		(size_t)(count - slot->levels_capacity) * sizeof(*up));
	slot->levels_up = up;

	slot->levels_capacity = count;
	return true;
}

static struct wlr_gles2_blur_slot *blur_slot_acquire(struct wlr_gles2_blur *blur,
		int width, int height) {
	struct wlr_gles2_blur_slot *lru = &blur->slots[0];
	for (int i = 0; i < WLR_GLES2_BLUR_CACHE_SLOTS; i++) {
		struct wlr_gles2_blur_slot *s = &blur->slots[i];
		if (s->last_used != 0 && s->width == width && s->height == height) {
			s->last_used = ++blur->use_counter;
			return s;
		}
		if (s->last_used < lru->last_used) {
			lru = s;
		}
	}
	lru->width = width;
	lru->height = height;
	lru->last_used = ++blur->use_counter;
	return lru;
}

static bool blur_level_ensure(struct wlr_gles2_blur_level *level,
		int width, int height) {
	if (width <= 0 || height <= 0) {
		return false;
	}

	if (level->tex != 0 && level->fbo != 0 &&
			level->width == width && level->height == height) {
		return true;
	}

	if (level->tex == 0) {
		glGenTextures(1, &level->tex);
	}
	if (level->fbo == 0) {
		glGenFramebuffers(1, &level->fbo);
	}

	glBindTexture(GL_TEXTURE_2D, level->tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
		GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glBindFramebuffer(GL_FRAMEBUFFER, level->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		GL_TEXTURE_2D, level->tex, 0);

	GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (status != GL_FRAMEBUFFER_COMPLETE) {
		wlr_log(WLR_ERROR, "Failed to create blur framebuffer: 0x%x", status);
		glDeleteFramebuffers(1, &level->fbo);
		glDeleteTextures(1, &level->tex);
		level->fbo = 0;
		level->tex = 0;
		level->width = level->height = 0;
		return false;
	}

	level->width = width;
	level->height = height;
	return true;
}

static void blur_slot_release(struct wlr_gles2_blur_slot *slot) {
	for (int i = 0; i < slot->levels_capacity; i++) {
		struct wlr_gles2_blur_level *levels[2] = {
			&slot->levels_down[i], &slot->levels_up[i],
		};
		for (int j = 0; j < 2; j++) {
			if (levels[j]->fbo != 0) {
				glDeleteFramebuffers(1, &levels[j]->fbo);
			}
			if (levels[j]->tex != 0) {
				glDeleteTextures(1, &levels[j]->tex);
			}
		}
	}
	free(slot->levels_down);
	free(slot->levels_up);
	*slot = (struct wlr_gles2_blur_slot){0};
}

void gles2_blur_cache_finish(struct wlr_gles2_renderer *renderer) {
	struct wlr_gles2_blur *blur = &renderer->blur;

	for (int s = 0; s < WLR_GLES2_BLUR_SOURCE_CACHE_SLOTS; s++) {
		blur_slot_release(&blur->sources[s].slot);
		blur->sources[s] = (struct wlr_gles2_blur_source_cache){0};
	}

	for (int s = 0; s < WLR_GLES2_BLUR_CACHE_SLOTS; s++) {
		struct wlr_gles2_blur_slot *slot = &blur->slots[s];
		for (int i = 0; i < slot->levels_capacity; i++) {
			if (slot->levels_down[i].fbo != 0) {
				glDeleteFramebuffers(1, &slot->levels_down[i].fbo);
			}
			if (slot->levels_down[i].tex != 0) {
				glDeleteTextures(1, &slot->levels_down[i].tex);
			}
			if (slot->levels_up[i].fbo != 0) {
				glDeleteFramebuffers(1, &slot->levels_up[i].fbo);
			}
			if (slot->levels_up[i].tex != 0) {
				glDeleteTextures(1, &slot->levels_up[i].tex);
			}
		}
		free(slot->levels_down);
		free(slot->levels_up);
		slot->levels_down = NULL;
		slot->levels_up = NULL;
		slot->levels_capacity = 0;
		slot->width = 0;
		slot->height = 0;
		slot->last_used = 0;
	}
	blur->use_counter = 0;
}

static void blur_draw_level(struct wlr_gles2_blur_shader *shader,
		const struct wlr_gles2_blur_level *src,
		const struct wlr_gles2_blur_level *dst, float radius) {
	glBindFramebuffer(GL_FRAMEBUFFER, dst->fbo);
	glViewport(0, 0, dst->width, dst->height);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);

	glUseProgram(shader->program);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, src->tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

	glUniform1i(shader->tex, 0);
	glUniform1f(shader->radius, radius);
	glUniform2f(shader->halfpixel,
		0.5f / (float)dst->width, 0.5f / (float)dst->height);
	glUniformMatrix3fv(shader->tex_proj, 1, GL_FALSE, identity_matrix);

	float proj[9];
	matrix_projection(proj, dst->width, dst->height,
		WL_OUTPUT_TRANSFORM_FLIPPED_180);
	struct wlr_box box = {
		.width = dst->width,
		.height = dst->height,
	};
	set_proj_matrix(shader->proj, proj, &box);

	glEnableVertexAttribArray(shader->pos_attrib);
	glVertexAttribPointer(shader->pos_attrib, 2, GL_FLOAT, GL_FALSE, 0,
		quad_verts);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	glDisableVertexAttribArray(shader->pos_attrib);
}

static void blur_restore_state(GLuint pass_fbo, int width, int height) {
	glBindFramebuffer(GL_FRAMEBUFFER, pass_fbo);
	glViewport(0, 0, width, height);
	glDisable(GL_SCISSOR_TEST);
	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glActiveTexture(GL_TEXTURE0);
}

/*
 * [mica] The wallpaper blur is computed once per wallpaper change instead of
 * once per frame, so it can afford more levels (a wider, softer blur).
 */
#define BLUR_SOURCE_MAX_LEVELS 6

static struct wlr_gles2_blur_source_cache *blur_source_cache_find(
		struct wlr_gles2_blur *blur, uint64_t key, int width, int height) {
	for (int i = 0; i < WLR_GLES2_BLUR_SOURCE_CACHE_SLOTS; i++) {
		struct wlr_gles2_blur_source_cache *c = &blur->sources[i];
		if (c->valid && c->key == key && c->width == width &&
				c->height == height) {
			c->last_used = ++blur->use_counter;
			return c;
		}
	}
	return NULL;
}

/* Capture the whole render target and blur it into the cache entry for `key`. */
static void blur_source_cache_update(struct wlr_gles2_renderer *renderer,
		GLuint pass_fbo, int buf_width, int buf_height,
		const struct wlr_render_blur_options *options) {
	struct wlr_gles2_blur *blur = &renderer->blur;

	struct wlr_gles2_blur_source_cache *entry = &blur->sources[0];
	for (int i = 0; i < WLR_GLES2_BLUR_SOURCE_CACHE_SLOTS; i++) {
		struct wlr_gles2_blur_source_cache *c = &blur->sources[i];
		if (c->key == options->source_cache_key) {
			entry = c;
			break;
		}
		if (c->last_used < entry->last_used) {
			entry = c;
		}
	}
	entry->key = options->source_cache_key;
	entry->valid = false;
	entry->last_used = ++blur->use_counter;

	int passes = (int)lroundf(log2f(fmaxf(options->radius, 2.0f))) - 1;
	if (passes < 1) {
		passes = 1;
	}
	if (passes > BLUR_SOURCE_MAX_LEVELS) {
		passes = BLUR_SOURCE_MAX_LEVELS;
	}

	struct wlr_gles2_blur_slot *slot = &entry->slot;
	if (!blur_slot_reserve(slot, passes + 1)) {
		return;
	}

	int width = buf_width, height = buf_height;
	if (!blur_level_ensure(&slot->levels_down[0], width, height)) {
		return;
	}
	for (int i = 1; i <= passes; i++) {
		width = (width + 1) / 2;
		height = (height + 1) / 2;
		if (!blur_level_ensure(&slot->levels_down[i], width, height)) {
			return;
		}
	}
	for (int i = 1; i < passes; i++) {
		if (!blur_level_ensure(&slot->levels_up[i],
				slot->levels_down[i].width,
				slot->levels_down[i].height)) {
			return;
		}
	}

	glBindFramebuffer(GL_FRAMEBUFFER, pass_fbo);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, slot->levels_down[0].tex);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, buf_width, buf_height);

	float radius = 2.0f;
	for (int i = 1; i <= passes; i++) {
		blur_draw_level(&blur->down, &slot->levels_down[i - 1],
			&slot->levels_down[i], radius);
	}
	for (int i = passes - 1; i >= 1; i--) {
		const struct wlr_gles2_blur_level *src_level =
			i + 1 == passes ? &slot->levels_down[passes] :
			&slot->levels_up[i + 1];
		blur_draw_level(&blur->up, src_level, &slot->levels_up[i], radius);
	}

	entry->blurred_level = 1;
	entry->blurred_is_down = passes == 1;
	entry->width = buf_width;
	entry->height = buf_height;
	entry->valid = true;
}

void gles2_render_pass_add_blur(struct wlr_gles2_render_pass *pass,
		const struct wlr_render_blur_options *options) {
	struct wlr_gles2_renderer *renderer = pass->buffer->renderer;
	struct wlr_gles2_blur *blur = &renderer->blur;
	struct wlr_buffer *buffer = pass->buffer->buffer;

	/* [rain-glass] allow composite pass when rain_enabled is active */
	/* [snow-glass] allow composite pass when rain_enabled or snow_enabled is active */
	if ((options->passes <= 0 || (options->strength <= 0.0f && !options->rain_enabled && !options->snow_enabled)) ||
			blur->composite.program == 0) {
		return;
	}

	GLuint pass_fbo = gles2_buffer_get_fbo(pass->buffer);
	if (pass_fbo == 0) {
		return;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, pass_fbo);

	struct wlr_box src = options->src_box;
	if (wlr_box_empty(&src)) {
		src = options->dst_box;
	}

	struct wlr_box buffer_box = {
		.width = buffer->width,
		.height = buffer->height,
	};
	if (!wlr_box_intersection(&src, &src, &buffer_box)) {
		return;
	}

	/* [mica] cached wallpaper blur: capture, or sample instead of copying */
	struct wlr_box dst = {0};
	const struct wlr_gles2_blur_level *blurred = NULL;
	const struct wlr_gles2_blur_level *original = NULL;
	if (options->source_cache_key != 0) {
		if (options->source_cache_update) {
			push_gles2_debug(renderer);
			blur_source_cache_update(renderer, pass_fbo,
				buffer->width, buffer->height, options);
			blur_restore_state(pass_fbo, buffer->width, buffer->height);
			pop_gles2_debug(renderer);
			return;
		}
		struct wlr_gles2_blur_source_cache *cache = blur_source_cache_find(blur,
			options->source_cache_key, buffer->width, buffer->height);
		if (cache != NULL) {
			src = buffer_box;
			struct wlr_box cdst = options->dst_box;
			if (!wlr_box_intersection(&cdst, &cdst, &buffer_box)) {
				return;
			}
			blurred = cache->blurred_is_down ?
				&cache->slot.levels_down[cache->blurred_level] :
				&cache->slot.levels_up[cache->blurred_level];
			original = &cache->slot.levels_down[0];
			push_gles2_debug(renderer);
			dst = cdst;
			goto composite;
		}
	}

	dst = options->dst_box;
	if (!wlr_box_intersection(&dst, &dst, &src)) {
		return;
	}

	/*
	 * Dual-kawase reaches further with each level but must sample its
	 * neighbours by about one texel per level. Feeding the requested radius
	 * straight into the tap offset (as this code used to) makes the taps skip
	 * 10+ texels, so every output pixel becomes one of a handful of
	 * far-apart samples: a coarse, blocky blur.
	 *
	 * So: one texel per level, and enough levels to cover the radius.
	 */
	int passes = (int)lroundf(log2f(fmaxf(options->radius, 2.0f))) - 1;
	if (passes < 1) {
		passes = 1;
	}
	if (passes > 4) {
		passes = 4;
	}

	struct wlr_gles2_blur_slot *slot = blur_slot_acquire(blur, src.width, src.height);
	if (!blur_slot_reserve(slot, passes + 1)) {
		return;
	}

	push_gles2_debug(renderer);

	// Level 0 holds a copy of the source box.
	int width = src.width, height = src.height;
	if (!blur_level_ensure(&slot->levels_down[0], width, height)) {
		goto out;
	}
	for (int i = 1; i <= passes; i++) {
		width = (width + 1) / 2;
		height = (height + 1) / 2;
		if (!blur_level_ensure(&slot->levels_down[i], width, height)) {
			goto out;
		}
	}
	/* [rain-glass] stop upsampling at quarter-res (level 2) when rain_enabled & passes >= 2
	 * to cut upsample fill-rate ~4x on heavily frosted rain glass */
	int up_stop = (options->rain_enabled && passes >= 2) ? 2 : 1;
	for (int i = up_stop; i < passes; i++) {
		if (!blur_level_ensure(&slot->levels_up[i],
				slot->levels_down[i].width,
				slot->levels_down[i].height)) {
			goto out;
		}
	}

	// Copy the source box out of the pass framebuffer.
	glBindFramebuffer(GL_FRAMEBUFFER, pass_fbo);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, slot->levels_down[0].tex);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
		src.x, src.y, src.width, src.height);

	float radius = 2.0f; // off = halfpixel * 2 = exactly one texel

	// Downsample.
	for (int i = 1; i <= passes; i++) {
		blur_draw_level(&blur->down, &slot->levels_down[i - 1],
			&slot->levels_down[i], radius);
	}

	/* [rain-glass] upsample down to up_stop (level 2 quarter-res for rain, level 1 half-res otherwise) */
	for (int i = passes - 1; i >= up_stop; i--) {
		const struct wlr_gles2_blur_level *src_level =
			i + 1 == passes ? &slot->levels_down[passes] :
			&slot->levels_up[i + 1];
		blur_draw_level(&blur->up, src_level, &slot->levels_up[i], radius);
	}

	blurred = passes > up_stop ? &slot->levels_up[up_stop] : &slot->levels_down[up_stop];
	original = &slot->levels_down[0];

composite:;
	// Composite the result back into the pass framebuffer.
	struct wlr_gles2_blur_composite_shader *shader = &blur->composite;

	glBindFramebuffer(GL_FRAMEBUFFER, pass_fbo);
	glViewport(0, 0, buffer->width, buffer->height);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	glUseProgram(shader->program);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, blurred->tex);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, original->tex);
	glUniform1i(shader->tex, 0);
	glUniform1i(shader->orig, 1);

	GLuint mask_tex = 0;
	if (options->mask_texture != NULL) {
		struct wlr_gles2_texture *mask =
			gles2_get_texture(options->mask_texture);
		if (mask->target == GL_TEXTURE_2D) {
			mask_tex = mask->tex;
		}
	}
	glActiveTexture(GL_TEXTURE2);
	glBindTexture(GL_TEXTURE_2D, mask_tex);
	if (mask_tex != 0) {
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}
	glUniform1i(shader->mask, 2);
	/* [rain-glass] if mask is DMA-BUF external or NULL, disable alpha mask sampling */
	if (mask_tex != 0) {
		glUniform4f(shader->mask_src, (float)options->mask_src_box.x,
			(float)options->mask_src_box.y,
			(float)options->mask_src_box.width,
			(float)options->mask_src_box.height);
	} else {
		glUniform4f(shader->mask_src, 0.0f, 0.0f, 0.0f, 0.0f);
	}

	glUniform1f(shader->strength, options->strength);
	glUniform1f(shader->saturation, options->saturation);
	glUniform1f(shader->brightness, options->brightness);
	glUniform1f(shader->contrast, options->contrast);
	glUniform1f(shader->noise, options->noise);
	glUniform4f(shader->tint, options->tint[0], options->tint[1],
		options->tint[2], options->tint[3]);
	glUniform1f(shader->tint_strength, options->tint_strength);
	glUniform1f(shader->refraction, options->refraction);
	glUniform1f(shader->bezel, options->bezel);
	glUniform1f(shader->thickness, options->thickness);
	glUniform1f(shader->ior, options->ior);
	glUniform1f(shader->dispersion, options->dispersion);
	glUniform1f(shader->specular, options->specular);
	glUniform1f(shader->specular_saturation, options->specular_saturation);
	glUniform1f(shader->scale_ratio, options->scale_ratio);
	glUniform1f(shader->inner_shadow_blur, options->inner_shadow_blur);
	glUniform1f(shader->inner_shadow_spread, options->inner_shadow_spread);
	glUniform4f(shader->inner_shadow_color, options->inner_shadow_color[0],
		options->inner_shadow_color[1], options->inner_shadow_color[2],
		options->inner_shadow_color[3]);
	struct wlr_box glass = options->glass_box;
	if (wlr_box_empty(&glass)) {
		glass = dst;
	}
	glUniform2f(shader->size, (float)glass.width, (float)glass.height);
	glUniform2f(shader->dst_origin,
		(float)(dst.x - glass.x), (float)(dst.y - glass.y));
	glUniform2f(shader->dst_size, (float)dst.width, (float)dst.height);
	glUniform2f(shader->src_origin,
		(float)(dst.x - src.x), (float)(dst.y - src.y));
	glUniform2f(shader->src_size, (float)src.width, (float)src.height);
	/* [rain-glass] */
	if (shader->rain_enabled >= 0) {
		glUniform1f(shader->rain_enabled, options->rain_enabled ? 1.0f : 0.0f);
		glUniform1f(shader->rain_time, options->rain_time);
		glUniform1f(shader->rain_intensity, options->rain_intensity);
		glUniform1f(shader->rain_drop_size, options->rain_drop_size);
		glUniform1f(shader->rain_drop_speed, options->rain_drop_speed);
		glUniform1f(shader->force_opaque_mask, options->force_opaque_mask ? 1.0f : 0.0f);
	}
	if (shader->opaque_glass >= 0) {
		glUniform1f(shader->opaque_glass, options->opaque_glass ? 1.0f : 0.0f);
	}
	if (shader->corner_top_radius >= 0) {
		glUniform1f(shader->corner_top_radius, options->corner_top_radius);
	}
	if (shader->corner_bottom_radius >= 0) {
		glUniform1f(shader->corner_bottom_radius, options->corner_bottom_radius);
	}
	/* [tahoe-glass] */
	if (shader->clear_glass >= 0) {
		glUniform1f(shader->clear_glass, options->clear_glass ? 1.0f : 0.0f);
	}
	if (shader->adaptive_tint >= 0) {
		glUniform1f(shader->adaptive_tint, options->adaptive_tint);
	}
	if (shader->adaptive_darken >= 0) {
		glUniform1f(shader->adaptive_darken, options->adaptive_darken);
	}
	if (shader->rim_crispness >= 0) {
		glUniform1f(shader->rim_crispness, options->rim_crispness);
	}
	if (shader->rim_dynamic >= 0) {
		glUniform1f(shader->rim_dynamic, options->rim_dynamic);
	}
	if (shader->meniscus >= 0) {
		glUniform1f(shader->meniscus, options->meniscus);
	}
	if (shader->top_sheen >= 0) {
		glUniform1f(shader->top_sheen, options->top_sheen);
	}
	if (shader->corner_radius >= 0) {
		glUniform1f(shader->corner_radius, options->corner_radius);
	}
	/* [snow-glass] */
	if (shader->snow_enabled >= 0) {
		glUniform1f(shader->snow_enabled, options->snow_enabled ? 1.0f : 0.0f);
		if (options->snow_enabled) {
			glUniform1f(shader->snow_time, options->snow_time);
			glUniform1f(shader->snow_intensity, options->snow_intensity);
			glUniform1f(shader->snow_frost, options->snow_frost);
			glUniform1f(shader->snow_cap, options->snow_cap ? 1.0f : 0.0f);
			glUniform1f(shader->snow_cap_height, options->snow_cap_height);
		}
	}
	glUniformMatrix3fv(shader->tex_proj, 1, GL_FALSE, identity_matrix);
	set_proj_matrix(shader->proj, pass->projection_matrix, &dst);

	pixman_region32_t region;
	pixman_region32_init_rect(&region, dst.x, dst.y, dst.width, dst.height);
	if (options->clip != NULL) {
		pixman_region32_intersect(&region, &region, options->clip);
	}

	int rects_len = 0;
	const pixman_box32_t *rects =
		pixman_region32_rectangles(&region, &rects_len);
	if (rects_len > 0) {
		glEnable(GL_SCISSOR_TEST);
		glEnableVertexAttribArray(shader->pos_attrib);
		glVertexAttribPointer(shader->pos_attrib, 2, GL_FLOAT, GL_FALSE, 0,
			quad_verts);

		for (int i = 0; i < rects_len; i++) {
			const pixman_box32_t *rect = &rects[i];
			int rect_width = rect->x2 - rect->x1;
			int rect_height = rect->y2 - rect->y1;
			if (rect_width <= 0 || rect_height <= 0) {
				continue;
			}
			glScissor(rect->x1, rect->y1, rect_width, rect_height);
			glDrawArrays(GL_TRIANGLES, 0, 6);
		}

		glDisableVertexAttribArray(shader->pos_attrib);
		glDisable(GL_SCISSOR_TEST);
	}

	pixman_region32_fini(&region);

out:
	blur_restore_state(pass_fbo, buffer->width, buffer->height);
	pop_gles2_debug(renderer);
}
