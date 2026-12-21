/*
 * This an unstable interface of wlroots. No guarantees are made regarding the
 * future consistency of this API.
 */
#ifndef WLR_USE_UNSTABLE
#error "Add -DWLR_USE_UNSTABLE to enable unstable wlroots features"
#endif

#ifndef WLR_RENDER_PASS_H
#define WLR_RENDER_PASS_H

#include <pixman.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/render/color.h>
#include <wlr/util/box.h>

struct wlr_renderer;
struct wlr_buffer;

/**
 * A render pass accumulates drawing operations until submitted to the GPU.
 */
struct wlr_render_pass;

/**
 * An object that can be queried after a render to get the duration of the render.
 */
struct wlr_render_timer;

struct wlr_buffer_pass_options {
	/* Timer to measure the duration of the render pass */
	struct wlr_render_timer *timer;
	/* Color transform to apply to the output of the render pass.
	 * Leave NULL to indicate the default transform (Gamma 2.2 encoding for
	 * sRGB monitors) */
	struct wlr_color_transform *color_transform;

	/* Signal a timeline synchronization point when the render pass completes.
	 *
	 * When a compositor provides a signal timeline, the renderer may skip
	 * implicit signal synchronization.
	 *
	 * Support for this feature is advertised by features.timeline in
	 * struct wlr_renderer.
	 */
	struct wlr_drm_syncobj_timeline *signal_timeline;
	uint64_t signal_point;
};

/**
 * Begin a new render pass with the supplied destination buffer.
 *
 * Callers must call wlr_render_pass_submit() once they are done with the
 * render pass.
 */
struct wlr_render_pass *wlr_renderer_begin_buffer_pass(struct wlr_renderer *renderer,
	struct wlr_buffer *buffer, const struct wlr_buffer_pass_options *options);

/**
 * Submit the render pass.
 *
 * The render pass cannot be used after this function is called.
 */
bool wlr_render_pass_submit(struct wlr_render_pass *render_pass);

/**
 * Blend modes.
 */
enum wlr_render_blend_mode {
	/* Pre-multiplied alpha (default) */
	WLR_RENDER_BLEND_MODE_PREMULTIPLIED,
	/* Blending is disabled */
	WLR_RENDER_BLEND_MODE_NONE,
};

/**
 * Filter modes.
 */
enum wlr_scale_filter_mode {
	/* bilinear texture filtering (default) */
	WLR_SCALE_FILTER_BILINEAR,
	/* nearest texture filtering */
	WLR_SCALE_FILTER_NEAREST,
};

struct wlr_render_texture_options {
	/* Source texture */
	struct wlr_texture *texture;
	/* Source coordinates, leave empty to render the whole texture */
	struct wlr_fbox src_box;
	/* Destination coordinates, width/height default to the texture size */
	struct wlr_box dst_box;
	/* Opacity between 0 (transparent) and 1 (opaque), leave NULL for opaque */
	const float *alpha;
	/* Clip region, leave NULL to disable clipping */
	const pixman_region32_t *clip;
	/* Transform applied to the source texture */
	enum wl_output_transform transform;
	/* Filtering */
	enum wlr_scale_filter_mode filter_mode;
	/* Blend mode */
	enum wlr_render_blend_mode blend_mode;
	/* Transfer function the source texture is encoded with */
	enum wlr_color_transfer_function transfer_function;
	/* Primaries describing the color volume of the source texture */
	const struct wlr_color_primaries *primaries;
	/* Color encoding of the source texture for YCbCr conversion to RGB */
	enum wlr_color_encoding color_encoding;
	/* Color range of the source texture */
	enum wlr_color_range color_range;
	/* Default: 1.0 */
	const float *luminance_multiplier;

	/* Wait for a timeline synchronization point before texturing.
	 *
	 * When a compositor provides a wait timeline, the renderer may skip
	 * implicit wait synchronization.
	 *
	 * Support for this feature is advertised by features.timeline in
	 * struct wlr_renderer.
	 */
	struct wlr_drm_syncobj_timeline *wait_timeline;
	uint64_t wait_point;
	/* [paper-mode] */
	bool paper_enabled;
	float paper_geom[4];
	float paper_seed;
	float paper_roughness;
	float paper_grain;
	bool paper_tape;
	/* [rain-glass-bg] */
	bool rain_bg_enabled;
	float rain_bg_time;
	float rain_bg_intensity;
	float rain_bg_speed;
	float rain_bg_wind;
	/* [snow-glass-tex] */
	bool snow_bg_enabled;
	float snow_bg_time;
	float snow_bg_intensity;
	float snow_bg_speed;
	float snow_bg_size_px;
	float snow_bg_wind;
	bool snow_win_enabled;
	float snow_win_geom[4];
	float snow_win_seed;
	float snow_win_frost;
	bool snow_win_cap;
	float snow_win_cap_h;
	/* [ssd-round-bottom] */
	bool round_bottom_enabled;
	float round_bottom_geom[4];
	float round_bottom_top_radius;
	float round_bottom_radius;
};

/**
 * Render a texture.
 */
void wlr_render_pass_add_texture(struct wlr_render_pass *render_pass,
	const struct wlr_render_texture_options *options);

/**
 * A color value.
 *
 * Each channel has values between 0 and 1 inclusive. The R, G, B
 * channels need to be pre-multiplied by A.
 */
struct wlr_render_color {
	float r, g, b, a;
};

struct wlr_render_rect_options {
	/* Rectangle coordinates */
	struct wlr_box box;
	/* Source color */
	struct wlr_render_color color;
	/* Clip region, leave NULL to disable clipping */
	const pixman_region32_t *clip;
	/* Blend mode */
	enum wlr_render_blend_mode blend_mode;
};

/**
 * Render a rectangle.
 */
void wlr_render_pass_add_rect(struct wlr_render_pass *render_pass,
	const struct wlr_render_rect_options *options);

/**
 * Parameters for wlr_render_pass_add_blur().
 *
 * The renderer copies the current contents of the render target inside
 * `dst_box`, blurs them and composites the result back, clipped to `clip`.
 * All coordinates are in buffer coordinates.
 */
struct wlr_render_blur_options {
	/*
	 * Area copied from the render target. Leave empty to copy dst_box.
	 * Callers should expand this by at least the blur radius so that edge
	 * pixels are not clamped.
	 */
	struct wlr_box src_box;
	/* Where the blurred result is composited. Must be inside src_box. */
	struct wlr_box dst_box;
	/*
	 * Full logical glass box in buffer coordinates for lens/bezel SDF.
	 * When dst_box is a partial-damage sub-rect, glass_box keeps the lens
	 * geometry anchored to the full window/panel. Leave empty to use dst_box.
	 */
	struct wlr_box glass_box;
	/*
	 * Client surface texture and the part of it covered by dst_box. Used
	 * as the glass shape: the client's own alpha gives an anti-aliased edge
	 * that matches the card, while the region clip keeps the drop shadow the
	 * client paints around it out of the glass.
	 */
	struct wlr_texture *mask_texture;
	struct wlr_fbox mask_src_box;
	/* Where the blurred result is composited. Must be non-NULL. */
	const pixman_region32_t *clip;
	/* Blur reach, in buffer pixels. */
	float radius;
	/* Number of downscale/upscale levels. 0 disables the effect. */
	int passes;

	/* Color grading of the blurred backdrop. */
	float noise;
	float brightness;
	float contrast;
	float saturation;
	/* Straight (non-premultiplied) tint color, rgb in [0, 1]. */
	float tint[4];
	float tint_strength;
	/* Blend between unblurred (0.0) and blurred (1.0) backdrop. */
	float strength;

	/* Rounded-rect mask radius in buffer pixels. 0 follows the clip shape. */
	/*
	 * Liquid-glass lens: bezel width and glass thickness in buffer pixels,
	 * refractive index and chromatic dispersion (0..1). `refraction` is the
	 * master 0..1 scale for the lensing.
	 */
	float bezel;
	float thickness;
	float ior;
	float dispersion;
	/* Specular edge highlight strength (0..1) and saturation boost. */
	float specular;
	float specular_saturation;
	/* Master scale for the refraction displacement. */
	float scale_ratio;
	/*
	 * Inner shadow, ported from the reference implementation's CSS
	 * `box-shadow: inset 0 0 <blur> <spread> <color>`.
	 */
	float inner_shadow_blur;
	float inner_shadow_spread;
	float inner_shadow_color[4];
	/* Master 0..1 scale for the lens displacement. */
	float refraction;
	/* [rain-glass] */
	bool rain_enabled;
	float rain_time;
	float rain_intensity;
	float rain_drop_size;
	float rain_drop_speed;
	bool force_opaque_mask;
	/* [mica] glass fully replaces the backdrop (client alpha only shapes it) */
	bool opaque_glass;
	float corner_top_radius;
	float corner_bottom_radius;
	/* [tahoe-glass] */
	bool clear_glass;
	float adaptive_tint;
	float adaptive_darken;
	float rim_crispness;
	float rim_dynamic;
	float meniscus;
	float top_sheen;
	float corner_radius;
	/* [snow-glass] */
	bool snow_enabled;
	float snow_time;
	float snow_intensity;
	float snow_frost;
	bool snow_cap;
	float snow_cap_height;
	/*
	 * [mica] Wallpaper blur source. When `source_cache_key` is non-zero the
	 * renderer keeps a blurred copy of the whole render target under that
	 * key. With `source_cache_update` set, the call (re)captures and blurs
	 * the full render target into the cache and composites nothing. Without
	 * it, the composite samples the cached blur at `dst_box` instead of
	 * copying and blurring the current backdrop; if no matching cache entry
	 * exists the renderer falls back to the regular backdrop blur.
	 */
	uint64_t source_cache_key;
	bool source_cache_update;
};

/**
 * Blur the current contents of the render target and composite the result.
 *
 * Renderers without blur support ignore this call.
 */
void wlr_render_pass_add_blur(struct wlr_render_pass *render_pass,
	const struct wlr_render_blur_options *options);

#endif
