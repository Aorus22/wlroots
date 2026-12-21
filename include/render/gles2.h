#ifndef RENDER_GLES2_H
#define RENDER_GLES2_H

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/interface.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>

#include "render/egl.h"

// mesa ships old GL headers that don't include this type, so for distros that use headers from
// mesa we need to def it ourselves until they update.
// https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/23144
typedef void (GL_APIENTRYP PFNGLGETINTEGER64VEXTPROC) (GLenum pname, GLint64 *data);

struct wlr_gles2_pixel_format {
	uint32_t drm_format;
	// optional field, if empty then internalformat = format
	GLint gl_internalformat;
	GLint gl_format, gl_type;
};

struct wlr_gles2_tex_shader {
	GLuint program;
	GLint proj;
	GLint tex_proj;
	GLint tex;
	GLint alpha;
	/* [paper-mode] */
	GLint paper_enabled;
	GLint paper_size;
	GLint paper_src;
	GLint paper_geom;
	GLint paper_seed;
	GLint paper_roughness;
	GLint paper_grain;
	GLint paper_tape;
	/* [rain-glass-bg] */
	GLint rain_bg_enabled;
	GLint rain_bg_size;
	GLint rain_bg_src;
	GLint rain_bg_time;
	GLint rain_bg_intensity;
	GLint rain_bg_speed;
	GLint rain_bg_wind;
	/* [snow-glass-tex] */
	GLint snow_bg_enabled;
	GLint snow_bg_size;
	GLint snow_bg_src;
	GLint snow_bg_time;
	GLint snow_bg_intensity;
	GLint snow_bg_speed;
	GLint snow_bg_size_px;
	GLint snow_bg_wind;
	GLint snow_win_enabled;
	GLint snow_win_size;
	GLint snow_win_src;
	GLint snow_win_geom;
	GLint snow_win_seed;
	GLint snow_win_frost;
	GLint snow_win_cap;
	GLint snow_win_cap_h;
	/* [ssd-round-bottom] */
	GLint round_bottom_enabled;
	GLint round_bottom_size;
	GLint round_bottom_src;
	GLint round_bottom_geom;
	GLint round_bottom_top_radius;
	GLint round_bottom_radius;
	GLint pos_attrib;
};

struct wlr_gles2_blur_shader {
	GLuint program;
	GLint proj;
	GLint tex_proj;
	GLint tex;
	GLint halfpixel;
	GLint radius;
	GLint pos_attrib;
};

struct wlr_gles2_blur_composite_shader {
	GLuint program;
	GLint proj;
	GLint tex_proj;
	GLint tex;
	GLint orig;
	GLint mask;
	GLint mask_src;
	GLint pos_attrib;
	GLint strength;
	GLint saturation;
	GLint brightness;
	GLint contrast;
	GLint noise;
	GLint tint;
	GLint tint_strength;
	GLint refraction;
	GLint bezel;
	GLint thickness;
	GLint ior;
	GLint dispersion;
	GLint specular;
	GLint specular_saturation;
	GLint scale_ratio;
	GLint inner_shadow_blur;
	GLint inner_shadow_spread;
	GLint inner_shadow_color;
	GLint size;
	GLint dst_origin;
	GLint dst_size;
	GLint src_origin;
	GLint src_size;
	/* [rain-glass] */
	GLint rain_enabled;
	GLint rain_time;
	GLint rain_intensity;
	GLint rain_drop_size;
	GLint rain_drop_speed;
	GLint force_opaque_mask;
	GLint opaque_glass;
	GLint corner_top_radius;
	GLint corner_bottom_radius;
	/* [tahoe-glass] */
	GLint clear_glass;
	GLint adaptive_tint;
	GLint adaptive_darken;
	GLint rim_crispness;
	GLint rim_dynamic;
	GLint meniscus;
	GLint top_sheen;
	GLint corner_radius;
	/* [snow-glass] */
	GLint snow_enabled;
	GLint snow_time;
	GLint snow_intensity;
	GLint snow_frost;
	GLint snow_cap;
	GLint snow_cap_height;
};

// One intermediate blur level: an RGBA8 texture and its FBO. Levels are
// cached per size and reused across frames.
struct wlr_gles2_blur_level {
	GLuint tex;
	GLuint fbo;
	int width, height;
};

#define WLR_GLES2_BLUR_CACHE_SLOTS 8

struct wlr_gles2_blur_slot {
	int width, height;
	uint64_t last_used;
	struct wlr_gles2_blur_level *levels_down;
	struct wlr_gles2_blur_level *levels_up;
	int levels_capacity;
};

// [mica] Blurred copy of a whole render target (one per output), reused
// across frames until the compositor recaptures it.
#define WLR_GLES2_BLUR_SOURCE_CACHE_SLOTS 4

struct wlr_gles2_blur_source_cache {
	uint64_t key;
	uint64_t last_used;
	bool valid;
	int width, height;
	int blurred_level;
	bool blurred_is_down;
	struct wlr_gles2_blur_slot slot;
};

struct wlr_gles2_blur {
	struct wlr_gles2_blur_shader down;
	struct wlr_gles2_blur_shader up;
	struct wlr_gles2_blur_composite_shader composite;

	struct wlr_gles2_blur_slot slots[WLR_GLES2_BLUR_CACHE_SLOTS];
	struct wlr_gles2_blur_source_cache sources[WLR_GLES2_BLUR_SOURCE_CACHE_SLOTS];
	uint64_t use_counter;
};

struct wlr_gles2_renderer {
	struct wlr_renderer wlr_renderer;

	struct wlr_egl *egl;
	int drm_fd;

	struct wlr_drm_format_set shm_texture_formats;

	const char *exts_str;
	struct {
		bool EXT_read_format_bgra;
		bool KHR_debug;
		bool OES_egl_image_external;
		bool OES_egl_image;
		bool EXT_texture_type_2_10_10_10_REV;
		bool OES_texture_half_float_linear;
		bool EXT_texture_norm16;
		bool EXT_disjoint_timer_query;
	} exts;

	struct {
		PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES;
		PFNGLDEBUGMESSAGECALLBACKKHRPROC glDebugMessageCallbackKHR;
		PFNGLDEBUGMESSAGECONTROLKHRPROC glDebugMessageControlKHR;
		PFNGLPOPDEBUGGROUPKHRPROC glPopDebugGroupKHR;
		PFNGLPUSHDEBUGGROUPKHRPROC glPushDebugGroupKHR;
		PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC glEGLImageTargetRenderbufferStorageOES;
		PFNGLGETGRAPHICSRESETSTATUSKHRPROC glGetGraphicsResetStatusKHR;
		PFNGLGENQUERIESEXTPROC glGenQueriesEXT;
		PFNGLDELETEQUERIESEXTPROC glDeleteQueriesEXT;
		PFNGLQUERYCOUNTEREXTPROC glQueryCounterEXT;
		PFNGLGETQUERYOBJECTIVEXTPROC glGetQueryObjectivEXT;
		PFNGLGETQUERYOBJECTUI64VEXTPROC glGetQueryObjectui64vEXT;
		PFNGLGETINTEGER64VEXTPROC glGetInteger64vEXT;
	} procs;

	struct {
		struct {
			GLuint program;
			GLint proj;
			GLint color;
			GLint pos_attrib;
		} quad;
		struct wlr_gles2_tex_shader tex_rgba;
		struct wlr_gles2_tex_shader tex_rgbx;
		struct wlr_gles2_tex_shader tex_ext;
	} shaders;

	struct wlr_gles2_blur blur;

	struct wl_list buffers; // wlr_gles2_buffer.link
	struct wl_list textures; // wlr_gles2_texture.link
};

struct wlr_gles2_render_timer {
	struct wlr_render_timer base;
	struct wlr_gles2_renderer *renderer;
	struct timespec cpu_start;
	struct timespec cpu_end;
	GLuint id;
	GLint64 gl_cpu_end;
};

struct wlr_gles2_buffer {
	struct wlr_buffer *buffer;
	struct wlr_gles2_renderer *renderer;
	struct wl_list link; // wlr_gles2_renderer.buffers
	bool external_only;

	EGLImageKHR image;
	GLuint rbo;
	GLuint fbo;
	GLuint tex;

	struct wlr_addon addon;
};

struct wlr_gles2_texture {
	struct wlr_texture wlr_texture;
	struct wlr_gles2_renderer *renderer;
	struct wl_list link; // wlr_gles2_renderer.textures

	GLenum target;

	// If this texture is imported from a buffer, the texture does not own
	// these states. They cannot be destroyed along with the texture in this
	// case.
	GLuint tex;
	GLuint fbo;

	bool has_alpha;

	uint32_t drm_format; // for mutable textures only, used to interpret upload data
	struct wlr_gles2_buffer *buffer; // for DMA-BUF imports only
};

struct wlr_gles2_render_pass {
	struct wlr_render_pass base;
	struct wlr_gles2_buffer *buffer;
	float projection_matrix[9];
	struct wlr_egl_context prev_ctx;
	struct wlr_gles2_render_timer *timer;
	struct wlr_drm_syncobj_timeline *signal_timeline;
	uint64_t signal_point;
};

bool is_gles2_pixel_format_supported(const struct wlr_gles2_renderer *renderer,
	const struct wlr_gles2_pixel_format *format);
const struct wlr_gles2_pixel_format *get_gles2_format_from_drm(uint32_t fmt);
const struct wlr_gles2_pixel_format *get_gles2_format_from_gl(
	GLint gl_format, GLint gl_type, bool alpha);
void get_gles2_shm_formats(const struct wlr_gles2_renderer *renderer,
	struct wlr_drm_format_set *out);

GLuint gles2_buffer_get_fbo(struct wlr_gles2_buffer *buffer);

void gles2_render_pass_add_blur(struct wlr_gles2_render_pass *pass,
	const struct wlr_render_blur_options *options);

// Frees the cached blur textures/FBOs. The caller must make the GL context
// current first.
void gles2_blur_cache_finish(struct wlr_gles2_renderer *renderer);

struct wlr_gles2_renderer *gles2_get_renderer(
	struct wlr_renderer *wlr_renderer);
struct wlr_gles2_render_timer *gles2_get_render_timer(
	struct wlr_render_timer *timer);
struct wlr_gles2_texture *gles2_get_texture(
	struct wlr_texture *wlr_texture);
struct wlr_gles2_buffer *gles2_buffer_get_or_create(struct wlr_gles2_renderer *renderer,
	struct wlr_buffer *wlr_buffer);

struct wlr_texture *gles2_texture_from_buffer(struct wlr_renderer *wlr_renderer,
	struct wlr_buffer *buffer);
void gles2_texture_destroy(struct wlr_gles2_texture *texture);

void push_gles2_debug_(struct wlr_gles2_renderer *renderer,
	const char *file, const char *func);
#define push_gles2_debug(renderer) push_gles2_debug_(renderer, _WLR_FILENAME, __func__)
void pop_gles2_debug(struct wlr_gles2_renderer *renderer);

struct wlr_gles2_render_pass *begin_gles2_buffer_pass(struct wlr_gles2_buffer *buffer,
	struct wlr_egl_context *prev_ctx, struct wlr_gles2_render_timer *timer,
	struct wlr_drm_syncobj_timeline *signal_timeline, uint64_t signal_point);

#endif
