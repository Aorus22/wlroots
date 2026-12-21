#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/backend.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_ext_background_effect_v1.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
#include "render/color.h"
#include "types/wlr_output.h"
#include "types/wlr_scene.h"
#include "util/array.h"
#include "util/env.h"
#include "util/time.h"

#include <wlr/config.h>

#if WLR_HAS_XWAYLAND
#include <wlr/xwayland/xwayland.h>
#endif

#define DMABUF_FEEDBACK_DEBOUNCE_FRAMES  30
#define HIGHLIGHT_DAMAGE_FADEOUT_TIME   250

bool scene_node_is_tree(const struct wlr_scene_node *node) {
	return node->type == WLR_SCENE_NODE_TREE ||
		node->type == WLR_SCENE_NODE_TRANSFORM;
}

struct wlr_scene_tree *wlr_scene_tree_from_node(struct wlr_scene_node *node) {
	assert(scene_node_is_tree(node));
	struct wlr_scene_tree *tree = wl_container_of(node, tree, node);
	return tree;
}

struct wlr_scene_transform *wlr_scene_transform_from_node(
		struct wlr_scene_node *node) {
	assert(node->type == WLR_SCENE_NODE_TRANSFORM);
	struct wlr_scene_transform *transform =
		wl_container_of(node, transform, tree.node);
	return transform;
}

struct wlr_scene_rect *wlr_scene_rect_from_node(struct wlr_scene_node *node) {
	assert(node->type == WLR_SCENE_NODE_RECT);
	struct wlr_scene_rect *rect = wl_container_of(node, rect, node);
	return rect;
}

struct wlr_scene_buffer *wlr_scene_buffer_from_node(
		struct wlr_scene_node *node) {
	assert(node->type == WLR_SCENE_NODE_BUFFER);
	struct wlr_scene_buffer *buffer = wl_container_of(node, buffer, node);
	return buffer;
}

struct wlr_scene *scene_node_get_root(struct wlr_scene_node *node) {
	struct wlr_scene_tree *tree;
	if (scene_node_is_tree(node)) {
		tree = wlr_scene_tree_from_node(node);
	} else {
		tree = node->parent;
	}

	while (tree->node.parent != NULL) {
		tree = tree->node.parent;
	}
	struct wlr_scene *scene = wl_container_of(tree, scene, tree);
	return scene;
}

static void _scene_node_invalidate_layout(struct wlr_scene_node *node) {
	if (!node->enabled || !node->layout.valid) {
		return;
	}
	if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			_scene_node_invalidate_layout(child);
		}
	}
	node->layout.valid = false;
}

static void scene_node_invalidate_layout(struct wlr_scene_node *node) {
	struct wlr_scene *root = scene_node_get_root(node);
	_scene_node_invalidate_layout(&root->tree.node);
}

static void scene_node_invalidate_bounding_box(struct wlr_scene_node *node) {
	if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		tree->bounding_box_valid = false;
		tree->bounding_box = (struct wlr_box){0};
	}

	if (node->parent && node->parent->bounding_box_valid) {
		scene_node_invalidate_bounding_box(&node->parent->node);
	}
}

static bool scene_node_get_bounding_box_unscaled(struct wlr_scene_node *node,
		struct wlr_box *box);

static void scene_tree_get_bounding_box_unscaled(struct wlr_scene_tree *scene_tree,
		struct wlr_box *box) {
	if (scene_tree->bounding_box_valid) {
		*box = scene_tree->bounding_box;
		return;
	}

	struct wlr_scene_node *child;
	scene_tree->bounding_box = (struct wlr_box){0};

	wl_list_for_each(child, &scene_tree->children, link) {
		struct wlr_box child_box;
		scene_node_get_bounding_box_unscaled(child, &child_box);
		child_box.x += child->x;
		child_box.y += child->y;
		wlr_box_bounds(&scene_tree->bounding_box,
			&scene_tree->bounding_box, &child_box);
	}

	scene_tree->bounding_box_valid = true;
	*box = scene_tree->bounding_box;
}

static bool scene_node_get_bounding_box_unscaled(struct wlr_scene_node *node,
		struct wlr_box *box) {
	*box = (struct wlr_box){0};
	if (!node->enabled) {
		return false;
	}

	switch (node->type) {
	case WLR_SCENE_NODE_TRANSFORM:;
		struct wlr_scene_transform *scene_transform =
			wlr_scene_transform_from_node(node);
		if (!wlr_box_empty(&scene_transform->dst_box)) {
			*box = scene_transform->dst_box;
			break;
		}
		// fallthrough
	case WLR_SCENE_NODE_TREE:;
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		scene_tree_get_bounding_box_unscaled(scene_tree, box);
		break;
	case WLR_SCENE_NODE_BUFFER:;
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
		struct wlr_box buffer_box = {0};
		if (scene_buffer->dst_width > 0 && scene_buffer->dst_height > 0) {
			// TODO: If dst size is set without a buffer, does that mean that
			// the buffer should have extents?
			buffer_box.width = scene_buffer->dst_width;
			buffer_box.height = scene_buffer->dst_height;
		} else {
			buffer_box.width = scene_buffer->buffer_width;
			buffer_box.height = scene_buffer->buffer_height;
			wlr_output_transform_coords(scene_buffer->transform,
					&buffer_box.width, &buffer_box.height);
		}
		wlr_box_bounds(box, box, &buffer_box);
		break;
	case WLR_SCENE_NODE_RECT:;
		struct wlr_scene_rect *scene_rect = wlr_scene_rect_from_node(node);
		struct wlr_box rect_box = {
			.width = scene_rect->width,
			.height = scene_rect->height,
		};
		wlr_box_bounds(box, box, &rect_box);
		break;
	}

	return !wlr_box_empty(box);
}

static void scene_node_update_layout(struct wlr_scene_node *node);

static void scene_node_get_scale(struct wlr_scene_node *node, double *h, double *v) {
	assert(node);
	scene_node_update_layout(node);
	*h = node->layout.scale.h;
	*v = node->layout.scale.v;
}

static bool scene_node_get_bounding_box(struct wlr_scene_node *node,
		struct wlr_fbox *fbox) {
	struct wlr_box box;
	bool result = scene_node_get_bounding_box_unscaled(node, &box);
	double h_scale, v_scale;
	scene_node_get_scale(node, &h_scale, &v_scale);
	fbox->width = box.width * h_scale;
	fbox->height = box.height * v_scale;
	fbox->x = box.x * h_scale;
	fbox->y = box.y * v_scale;
	return result;
}

static void scene_node_update_layout(struct wlr_scene_node *node) {
	if (node->layout.valid) {
		return;
	}

	bool enabled = node->enabled;
	double lx = node->x, ly = node->y;
	double h_scale = 1.0, v_scale = 1.0;

	if (node->parent) {
		struct wlr_scene_tree *scene_tree = node->parent;
		struct wlr_scene_node *parent = &scene_tree->node;
		double x_off = 0, y_off = 0;

		scene_node_update_layout(parent);

		enabled = enabled && scene_tree->node.layout.enabled;

		h_scale *= parent->layout.scale.h;
		v_scale *= parent->layout.scale.v;

		if (parent->type == WLR_SCENE_NODE_TRANSFORM) {
			struct wlr_scene_transform *scene_transform =
				wlr_scene_transform_from_node(parent);

			if (!wlr_box_empty(&scene_transform->dst_box)) {
				// This is the non-transformed source box
				struct wlr_box src_box;
				scene_tree_get_bounding_box_unscaled(scene_tree, &src_box);

				// Translate before scaling
				x_off = h_scale * (scene_transform->dst_box.x - src_box.x);
				y_off = v_scale * (scene_transform->dst_box.y - src_box.y);

				if (!wlr_box_empty(&src_box)) {
					h_scale *= (double)scene_transform->dst_box.width /
						src_box.width;
					v_scale *= (double)scene_transform->dst_box.height /
						src_box.height;
				}
			}
		}

		lx = parent->layout.coords.x + lx * h_scale + x_off;
		ly = parent->layout.coords.y + ly * v_scale + y_off;
	}

	node->layout.coords.x = lx;
	node->layout.coords.y = ly;
	node->layout.scale.h = h_scale;
	node->layout.scale.v = v_scale;
	node->layout.enabled = enabled;
	node->layout.valid = true;
}

static bool scene_node_coords(struct wlr_scene_node *node,
		double *lx_ptr, double *ly_ptr) {
	assert(node);
	scene_node_update_layout(node);
	*lx_ptr = node->layout.coords.x;
	*ly_ptr = node->layout.coords.y;
	return node->layout.enabled;
}

bool scene_node_get_extents(struct wlr_scene_node *node, struct wlr_box *box) {
	*box = (struct wlr_box){0};
	double lx, ly;
	if (!scene_node_coords(node, &lx, &ly)) {
		return false;
	}
	struct wlr_fbox fbox;
	if (!scene_node_get_bounding_box(node, &fbox)) {
		return false;
	}
	box->x = round(fbox.x + lx);
	box->y = round(fbox.y + ly);
	box->width = round(fbox.x + lx + fbox.width) - box->x;
	box->height = round(fbox.y + ly + fbox.height) - box->y;
	return true;
}

static void scene_node_init(struct wlr_scene_node *node,
		enum wlr_scene_node_type type, struct wlr_scene_tree *parent) {
	*node = (struct wlr_scene_node){
		.type = type,
		.parent = parent,
		.enabled = true,
	};

	scene_node_invalidate_layout(node);
	scene_node_invalidate_bounding_box(node);

	wl_list_init(&node->link);

	wl_signal_init(&node->events.destroy);
	pixman_region32_init(&node->visible);

	if (parent != NULL) {
		wl_list_insert(parent->children.prev, &node->link);
	}

	wlr_addon_set_init(&node->addons);
}

struct highlight_region {
	pixman_region32_t region;
	struct timespec when;
	struct wl_list link;
};

static void scene_buffer_set_buffer(struct wlr_scene_buffer *scene_buffer,
	struct wlr_buffer *buffer);
static void scene_buffer_set_texture(struct wlr_scene_buffer *scene_buffer,
	struct wlr_texture *texture);

void wlr_scene_node_destroy(struct wlr_scene_node *node) {
	if (node == NULL) {
		return;
	}

	// We want to call the destroy listeners before we do anything else
	// in case the destroy signal would like to remove children before they
	// are recursively destroyed.
	wl_signal_emit_mutable(&node->events.destroy, NULL);
	wlr_addon_set_finish(&node->addons);

	wlr_scene_node_set_enabled(node, false);

	struct wlr_scene *scene = scene_node_get_root(node);
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		scene_buffer_set_buffer(scene_buffer, NULL);
		scene_buffer_set_texture(scene_buffer, NULL);
		pixman_region32_fini(&scene_buffer->opaque_region);
		wlr_drm_syncobj_timeline_unref(scene_buffer->wait_timeline);

		assert(wl_list_empty(&scene_buffer->events.outputs_update.listener_list));
		assert(wl_list_empty(&scene_buffer->events.output_sample.listener_list));
		assert(wl_list_empty(&scene_buffer->events.frame_done.listener_list));
	} else if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);

		if (scene_tree == &scene->tree) {
			assert(!node->parent);
			struct wlr_scene_output *scene_output, *scene_output_tmp;
			wl_list_for_each_safe(scene_output, scene_output_tmp, &scene->outputs, link) {
				wlr_scene_output_destroy(scene_output);
			}

			wl_list_remove(&scene->linux_dmabuf_v1_destroy.link);
			wl_list_remove(&scene->gamma_control_manager_v1_destroy.link);
			wl_list_remove(&scene->gamma_control_manager_v1_set_gamma.link);
		} else {
			assert(node->parent);
		}

		struct wlr_scene_node *child, *child_tmp;
		wl_list_for_each_safe(child, child_tmp,
				&scene_tree->children, link) {
			wlr_scene_node_destroy(child);
		}
	}

	assert(wl_list_empty(&node->events.destroy.listener_list));

	wl_list_remove(&node->link);
	pixman_region32_fini(&node->visible);
	free(node);
}

static void scene_tree_init(struct wlr_scene_tree *tree,
		struct wlr_scene_tree *parent) {
	*tree = (struct wlr_scene_tree){0};
	scene_node_init(&tree->node, WLR_SCENE_NODE_TREE, parent);
	wl_list_init(&tree->children);
}

struct wlr_scene *wlr_scene_create(void) {
	struct wlr_scene *scene = calloc(1, sizeof(*scene));
	if (scene == NULL) {
		return NULL;
	}

	scene_tree_init(&scene->tree, NULL);

	wl_list_init(&scene->outputs);
	wl_list_init(&scene->linux_dmabuf_v1_destroy.link);
	wl_list_init(&scene->gamma_control_manager_v1_destroy.link);
	wl_list_init(&scene->gamma_control_manager_v1_set_gamma.link);

	scene->restack_xwayland_surfaces = true;

	/* Blur is opt-in: the compositor enables it via wlr_scene_set_blur_options() */
	scene->blur = (struct wlr_scene_blur_options){
		.passes = 0,
		.radius = 20.0f,
		.noise = 0.015f,
		.brightness = 1.0f,
		.contrast = 1.0f,
		.saturation = 1.05f,
		.tint = { 1.0f, 1.0f, 1.0f, 1.0f },
		.tint_strength = 0.0f,
		.strength = 1.0f,
		.bezel = 24.0f,
		.thickness = 32.0f,
		.ior = 2.0f,
		.dispersion = 0.1f,
		.specular = 0.5f,
		.specular_saturation = 4.0f,
		.scale_ratio = 1.0f,
		.inner_shadow_blur = 20.0f,
		.inner_shadow_spread = -5.0f,
		.inner_shadow_color = { 1.0f, 1.0f, 1.0f, 1.0f },
		.refraction = 0.0f,
		/* [tahoe-glass] */
		.clear_glass = false,
		.adaptive_tint = 0.0f,
		.adaptive_darken = 0.0f,
		.rim_crispness = 0.0f,
		.rim_dynamic = 0.0f,
		.meniscus = 0.0f,
		.top_sheen = 0.0f,
		.corner_radius = 0.0f,
	};

	const char *debug_damage_options[] = {
		"none",
		"rerender",
		"highlight",
		NULL
	};

	scene->debug_damage_option = env_parse_switch("WLR_SCENE_DEBUG_DAMAGE", debug_damage_options);
	scene->direct_scanout = !env_parse_bool("WLR_SCENE_DISABLE_DIRECT_SCANOUT");
	scene->calculate_visibility = !env_parse_bool("WLR_SCENE_DISABLE_VISIBILITY");
	scene->highlight_transparent_region = env_parse_bool("WLR_SCENE_HIGHLIGHT_TRANSPARENT_REGION");

	return scene;
}

struct wlr_scene_tree *wlr_scene_tree_create(struct wlr_scene_tree *parent) {
	assert(parent);

	struct wlr_scene_tree *tree = calloc(1, sizeof(*tree));
	if (tree == NULL) {
		return NULL;
	}

	scene_tree_init(tree, parent);
	return tree;
}

struct wlr_scene_transform *wlr_scene_transform_create(
		struct wlr_scene_tree *parent) {
	assert(parent);

	struct wlr_scene_transform *transform = calloc(1, sizeof(*transform));
	if (transform == NULL) {
		return NULL;
	}

	scene_tree_init(&transform->tree, parent);
	transform->node.type = WLR_SCENE_NODE_TRANSFORM;
	transform->opacity = 1.0f;

	return transform;
}

static float scene_node_transform_opacity(const struct wlr_scene_node *node) {
	float opacity = 1.0f;
	for (struct wlr_scene_tree *parent = node->parent; parent != NULL;
			parent = parent->node.parent) {
		if (parent->node.type == WLR_SCENE_NODE_TRANSFORM) {
			struct wlr_scene_transform *transform =
				wlr_scene_transform_from_node(&parent->node);
			opacity *= transform->opacity;
		}
	}
	return opacity;
}

bool scene_nodes_in_box(struct wlr_scene_node *node, struct wlr_box *box,
		scene_node_box_iterator_func_t iterator, void *user_data) {
	if (!node->enabled) {
		return false;
	}

	struct wlr_box extents;
	scene_node_get_extents(node, &extents);

	if (!wlr_box_intersects(&extents, box)) {
		return false;
	}

	switch (node->type) {
	case WLR_SCENE_NODE_TREE:
	case WLR_SCENE_NODE_TRANSFORM:;
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each_reverse(child, &scene_tree->children, link) {
			if (scene_nodes_in_box(child, box, iterator, user_data)) {
				return true;
			}
		}
		break;
	case WLR_SCENE_NODE_RECT:
	case WLR_SCENE_NODE_BUFFER:;
		return iterator(node, user_data);
	}

	return false;
}

static bool scene_surface_blur_by_namespace(struct wlr_scene *scene,
		struct wlr_scene_surface *scene_surface);
static bool scene_surface_blur_by_app_id(struct wlr_scene *scene,
		struct wlr_scene_surface *scene_surface);

static struct wlr_scene_tree *find_bottom_corner_tree(struct wlr_scene_node *node) {
	for (struct wlr_scene_tree *t = node->parent; t != NULL; t = t->node.parent) {
		if ((t->corner_top_radius > 0 || t->corner_bottom_radius > 0) &&
				t->corner_width > 0 && t->corner_height > 0) {
			return t;
		}
	}
	return NULL;
}

static void subtract_bottom_corners_from_opaque(struct wlr_scene_node *node,
		pixman_region32_t *opaque) {
	struct wlr_scene_tree *round_tree = find_bottom_corner_tree(node);
	if (round_tree == NULL) {
		return;
	}
	int tx = 0, ty = 0;
	wlr_scene_node_coords(&round_tree->node, &tx, &ty);
	int w = round_tree->corner_width;
	int h = round_tree->corner_height;
	pixman_region32_t corners;
	pixman_region32_init(&corners);
	if (round_tree->corner_top_radius > 0) {
		int rt = round_tree->corner_top_radius + 1;
		pixman_region32_union_rect(&corners, &corners, tx, ty, rt, rt);
		pixman_region32_union_rect(&corners, &corners, tx + w - rt, ty, rt, rt);
	}
	if (round_tree->corner_bottom_radius > 0) {
		int rb = round_tree->corner_bottom_radius + 1;
		pixman_region32_union_rect(&corners, &corners, tx, ty + h - rb, rb, rb);
		pixman_region32_union_rect(&corners, &corners, tx + w - rb, ty + h - rb, rb, rb);
	}
	pixman_region32_subtract(opaque, opaque, &corners);
	pixman_region32_fini(&corners);
}

static void scene_node_opaque_region(struct wlr_scene_node *node,
		pixman_region32_t *opaque) {
	if (scene_node_transform_opacity(node) < 1.0f) {
		return;
	}

	struct wlr_box extents;
	scene_node_get_extents(node, &extents);

	if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *scene_rect = wlr_scene_rect_from_node(node);
		if (scene_rect->color[3] != 1) {
			return;
		}
	} else if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		if (!scene_buffer->buffer) {
			return;
		}

		if (scene_buffer->opacity != 1 || scene_buffer->backdrop_blur) {
			return;
		}

		if (!scene_buffer->buffer_is_opaque) {
			struct wlr_scene_surface *scene_surface =
				wlr_scene_surface_try_from_buffer(scene_buffer);
			struct wlr_scene *scene = scene_node_get_root(node);
			if (scene_surface != NULL && scene != NULL &&
					scene->blur.passes > 0 && scene->blur.strength > 0.0f &&
					(scene_surface_blur_by_namespace(scene, scene_surface) ||
					scene_surface_blur_by_app_id(scene, scene_surface))) {
				return;
			}
			pixman_region32_copy(opaque, &scene_buffer->opaque_region);
			pixman_region32_intersect_rect(opaque, opaque, 0, 0, extents.width,
				extents.height);
			pixman_region32_translate(opaque, extents.x, extents.y);
			subtract_bottom_corners_from_opaque(node, opaque);
			return;
		}
	}

	pixman_region32_fini(opaque);
	pixman_region32_init_rect(opaque, extents.x, extents.y, extents.width, extents.height);
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		subtract_bottom_corners_from_opaque(node, opaque);
	}
}

struct scene_update_data {
	pixman_region32_t *visible;
	const pixman_region32_t *update_region;
	struct wlr_box update_box;
	struct wl_list *outputs;
	bool calculate_visibility;
	bool restack_xwayland_surfaces;

#if WLR_HAS_XWAYLAND
	struct wlr_xwayland_surface *restack_above;
#endif
};

static uint32_t region_area(const pixman_region32_t *region) {
	uint32_t area = 0;

	int nrects;
	pixman_box32_t *rects = pixman_region32_rectangles(region, &nrects);
	for (int i = 0; i < nrects; ++i) {
		area += (rects[i].x2 - rects[i].x1) * (rects[i].y2 - rects[i].y1);
	}

	return area;
}

static void scale_region(pixman_region32_t *region, float scale, bool round_up) {
	wlr_region_scale(region, region, scale);

	if (round_up && floor(scale) != scale) {
		wlr_region_expand(region, region, 1);
	}
}

struct render_list_entry {
	struct wlr_scene_node *node;
	bool highlight_transparent_region;
};

struct render_data {
	enum wl_output_transform transform;
	float scale;
	struct wlr_box logical;
	int trans_width, trans_height;

	struct wlr_scene_output *output;

	struct wlr_render_pass *render_pass;
	pixman_region32_t damage;

	/* [mica] drawing the wallpaper for the blur cache: no blur, no effects */
	bool capturing_blur_source;
};

static void logical_to_buffer_coords(pixman_region32_t *region, const struct render_data *data,
		bool round_up) {
	enum wl_output_transform transform = wlr_output_transform_invert(data->transform);
	scale_region(region, data->scale, round_up);
	wlr_region_transform(region, region, transform, data->trans_width, data->trans_height);
}

static void output_to_buffer_coords(pixman_region32_t *damage, struct wlr_output *output) {
	int width, height;
	wlr_output_transformed_resolution(output, &width, &height);

	wlr_region_transform(damage, damage,
		wlr_output_transform_invert(output->transform), width, height);
}

static int scale_length(int length, int offset, float scale) {
	return round((offset + length) * scale) - round(offset * scale);
}

static void scale_box(struct wlr_box *box, float scale) {
	box->width = scale_length(box->width, box->x, scale);
	box->height = scale_length(box->height, box->y, scale);
	box->x = round(box->x * scale);
	box->y = round(box->y * scale);
}

static void transform_output_box(struct wlr_box *box, const struct render_data *data) {
	enum wl_output_transform transform = wlr_output_transform_invert(data->transform);
	scale_box(box, data->scale);
	wlr_box_transform(box, box, transform, data->trans_width, data->trans_height);
}

/*
 * A shell surface (bar, panel) may paint several translucent islands on one
 * surface without declaring a blur region. The compositor can name such
 * layer-shell namespaces in its config; the surface's alpha then decides which
 * pixels become glass.
 */
static bool scene_surface_blur_by_namespace(struct wlr_scene *scene,
		struct wlr_scene_surface *scene_surface) {
	if (scene->blur.blur_namespaces_len == 0) {
		return false;
	}
	struct wlr_layer_surface_v1 *layer_surface =
		wlr_layer_surface_v1_try_from_wlr_surface(scene_surface->surface);
	if (layer_surface == NULL || layer_surface->namespace == NULL) {
		return false;
	}
	for (size_t i = 0; i < scene->blur.blur_namespaces_len; i++) {
		if (!strcmp(layer_surface->namespace,
				scene->blur.blur_namespaces[i])) {
			return true;
		}
	}
	return false;
}

static bool scene_surface_blur_by_app_id(struct wlr_scene *scene,
		struct wlr_scene_surface *scene_surface) {
	if (scene == NULL || scene->blur.blur_apps_len == 0) {
		return false;
	}
	struct wlr_surface *root = wlr_surface_get_root_surface(scene_surface->surface);
	if (root == NULL) {
		return false;
	}
	struct wlr_xdg_toplevel *toplevel =
		wlr_xdg_toplevel_try_from_wlr_surface(root);
	if (toplevel == NULL || toplevel->app_id == NULL) {
		return false;
	}
	for (size_t i = 0; i < scene->blur.blur_apps_len; i++) {
		if (scene->blur.blur_apps[i][0] != 0 &&
				strstr(toplevel->app_id, scene->blur.blur_apps[i]) != NULL) {
			return true;
		}
	}
	return false;
}

/*
 * Map the ext-background-effect-v1 blur region of a scene surface to output
 * buffer coordinates.
 *
 * The region is in surface-local coordinates. `dst_box` is the on-screen box
 * of the node in buffer coordinates, so the mapping is a simple scale and
 * translate. Rotated buffers/outputs are skipped for now.
 */
/* [rain-glass] backdrop effect & occlusion helpers */
/* [force-transparency] check whether an SSD titlebar belongs to a maximized window */
static bool scene_tree_has_maximized_toplevel(struct wlr_scene_tree *tree, int depth) {
	if (!tree || depth > 4) {
		return false;
	}
	struct wlr_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		if (!child->enabled) {
			continue;
		}
		if (child->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(
				wlr_scene_buffer_from_node(child));
			if (ss && ss->surface) {
				struct wlr_surface *root = wlr_surface_get_root_surface(ss->surface);
				struct wlr_xdg_toplevel *tl = root ?
					wlr_xdg_toplevel_try_from_wlr_surface(root) : NULL;
				if (tl && tl->current.maximized) {
					return true;
				}
			}
		} else if (child->type == WLR_SCENE_NODE_TREE ||
				child->type == WLR_SCENE_NODE_TRANSFORM) {
			if (scene_tree_has_maximized_toplevel((struct wlr_scene_tree *)child, depth + 1)) {
				return true;
			}
		}
	}
	return false;
}

static bool scene_buffer_is_force_transparent_ssd(const struct wlr_scene *scene,
		struct wlr_scene_buffer *scene_buffer,
		const struct render_data *data, const struct wlr_box *dst_box) {
	if (!scene || !scene->blur.force_transparency || scene->blur.force_opacity >= 0.995f) {
		return false;
	}
	if (!scene_buffer || !scene_buffer->backdrop_blur) {
		return false;
	}
	if (scene->blur.skip_maximized) {
		if (data && dst_box && dst_box->width >= data->trans_width - 2) {
			return false;
		}
		/* Walk up titlebar subtree -> titlebar tree -> ssd tree -> view scene_tree */
		struct wlr_scene_tree *parent = scene_buffer->node.parent;
		for (int i = 0; i < 4 && parent != NULL; i++) {
			if (&parent->node == &scene->tree.node) {
				break;
			}
			if (scene_tree_has_maximized_toplevel(parent, 0)) {
				return false;
			}
			parent = parent->node.parent;
		}
	}
	return true;
}

/* [force-transparency] check whether a scene surface should receive compositor force transparency */
static bool scene_surface_is_force_transparent(const struct wlr_scene *scene,
		struct wlr_scene_surface *scene_surface,
		const struct render_data *data, const struct wlr_box *dst_box) {
	if (!scene || !scene->blur.force_transparency || scene->blur.force_opacity >= 0.995f) {
		return false;
	}
	if (!scene_surface || !scene_surface->surface) {
		return false;
	}
	if (dst_box && (dst_box->width < 48 || dst_box->height < 36)) {
		return false;
	}
	struct wlr_surface *root_surf = wlr_surface_get_root_surface(scene_surface->surface);
	if (!root_surf) {
		return false;
	}
	struct wlr_xdg_toplevel *tl = wlr_xdg_toplevel_try_from_wlr_surface(root_surf);
	if (tl) {
		if (tl->current.fullscreen) {
			return false;
		}
		if (scene->blur.skip_maximized && tl->current.maximized) {
			return false;
		}
		struct wlr_box geo = tl->base->geometry;
		int gw = geo.width > 0 ? geo.width : root_surf->current.width;
		int gh = geo.height > 0 ? geo.height : root_surf->current.height;
		return gw >= 120 && gh >= 80;
	}
	if (root_surf->role && root_surf->role->name &&
			strcmp(root_surf->role->name, "xwayland_surface") == 0) {
		if (data && dst_box &&
				dst_box->width >= data->trans_width - 2 &&
				dst_box->height >= data->trans_height - 2) {
			return false;
		}
		return true;
	}
	return false;
}

/*
 * [mica] A node inside a blur-source (wallpaper) tree changed: the cached
 * wallpaper blur must be rebuilt.
 */
static void scene_node_mark_blur_source_dirty(struct wlr_scene_node *node) {
	for (struct wlr_scene_node *n = node; n != NULL;
			n = n->parent != NULL ? &n->parent->node : NULL) {
		if ((n->type == WLR_SCENE_NODE_TREE ||
				n->type == WLR_SCENE_NODE_TRANSFORM) &&
				((struct wlr_scene_tree *)n)->blur_source) {
			scene_node_get_root(node)->blur_source_gen++;
			return;
		}
	}
}

static bool scene_blur_source_is_wallpaper(const struct wlr_scene *scene) {
	return scene->blur.source == WLR_SCENE_BLUR_SOURCE_WALLPAPER &&
		scene->blur.passes > 0;
}

static bool scene_has_backdrop_effect(const struct wlr_scene *scene) {
	return scene && ((scene->blur.passes > 0 && scene->blur.strength > 0.0f) ||
		scene->rain.enabled || scene->snow.enabled);
}

/*
 * [mica] In wallpaper-source mode, any non-opaque toplevel window (e.g. file
 * manager or app with translucent sidebar/headerbar theme) should receive the
 * cached wallpaper backdrop even without ext-background-effect-v1 or <blurApp>,
 * so translucent chrome does not alpha-blend sharply onto windows behind it.
 */
static bool scene_surface_is_mica_toplevel(const struct wlr_scene *scene,
		struct wlr_scene_surface *scene_surface,
		const struct render_data *data, const struct wlr_box *dst_box) {
	if (!scene || !scene_blur_source_is_wallpaper(scene) ||
			!data || !data->output || !data->output->blur_source_valid) {
		return false;
	}
	if (!scene_surface || !scene_surface->surface ||
			scene_surface->buffer->buffer_is_opaque) {
		return false;
	}
	if (dst_box && (dst_box->width < 48 || dst_box->height < 36)) {
		return false;
	}
	struct wlr_surface *root_surf = wlr_surface_get_root_surface(scene_surface->surface);
	if (!root_surf) {
		return false;
	}
	struct wlr_xdg_toplevel *tl = wlr_xdg_toplevel_try_from_wlr_surface(root_surf);
	if (tl) {
		if (tl->current.fullscreen) {
			return false;
		}
		struct wlr_box geo = tl->base->geometry;
		int gw = geo.width > 0 ? geo.width : root_surf->current.width;
		int gh = geo.height > 0 ? geo.height : root_surf->current.height;
		return gw >= 120 && gh >= 80;
	}
	if (root_surf->role && root_surf->role->name &&
			strcmp(root_surf->role->name, "xwayland_surface") == 0) {
		if (data && dst_box &&
				dst_box->width >= data->trans_width - 2 &&
				dst_box->height >= data->trans_height - 2) {
			return false;
		}
		return true;
	}
	return false;
}

static bool scene_rain_root_is_occluded(const struct wlr_scene *scene,
		const struct wlr_surface *root) {
	if (!scene || !root) {
		return false;
	}
	for (int i = 0; i < scene->rain_skip_blur_len; i++) {
		if (scene->rain_skip_blur_roots[i] == root) {
			return true;
		}
	}
	return false;
}

/* [rain-glass] ensure at most 1 blur+rain pass per toplevel root per frame
 * (prevents 2x full-window blur on multi-surface apps like Zen/Gecko WebRender) */
static bool scene_rain_root_already_blurred(struct wlr_scene *scene,
		struct wlr_surface *root) {
	if (!scene || !root || !scene->rain.enabled) {
		return false;
	}
	for (int i = 0; i < scene->rain_blurred_len; i++) {
		if (scene->rain_blurred_roots[i] == root) {
			return true;
		}
	}
	if (scene->rain_blurred_len < 32) {
		scene->rain_blurred_roots[scene->rain_blurred_len++] = root;
	}
	return false;
}

static bool scene_surface_blur_region(struct wlr_scene *scene,
		struct wlr_scene_surface *scene_surface,
		const struct render_data *data, const struct wlr_box *dst_box,
		pixman_region32_t *out) {
	if (!scene_has_backdrop_effect(scene)) {
		return false;
	}
	if (scene_surface->buffer->transform != WL_OUTPUT_TRANSFORM_NORMAL ||
			data->transform != WL_OUTPUT_TRANSFORM_NORMAL) {
		return false;
	}

	int node_w = scene_surface->buffer->dst_width;
	int node_h = scene_surface->buffer->dst_height;
	if (node_w <= 0 || node_h <= 0 || dst_box->width <= 0 || dst_box->height <= 0) {
		return false;
	}

	const struct wlr_ext_background_effect_surface_v1_state *state =
		wlr_ext_background_effect_v1_get_surface_state(scene_surface->surface);
	bool have_region = state != NULL &&
		!pixman_region32_empty(&state->blur_region);
	struct wlr_surface *blur_root = wlr_surface_get_root_surface(scene_surface->surface);
	bool forced = !scene_rain_root_is_occluded(scene, blur_root) &&
		scene_surface_is_force_transparent(scene, scene_surface, data, dst_box);
	bool mica_toplevel = false;
	if (!have_region && !forced) {
		if (scene_rain_root_is_occluded(scene, blur_root)) {
			return false;
		}
		mica_toplevel = scene_surface_is_mica_toplevel(scene, scene_surface, data, dst_box);
		if (!mica_toplevel) {
			if (scene_surface->buffer->buffer_is_opaque) {
				return false;
			}
			if (!scene_surface_blur_by_namespace(scene, scene_surface) &&
					!scene_surface_blur_by_app_id(scene, scene_surface)) {
				return false;
			}
		}
	}

	struct wlr_box clip = scene_surface->clip;
	pixman_region32_t region;
	pixman_region32_init(&region);
	if (have_region && !forced) {
		pixman_region32_copy(&region, &state->blur_region);
		pixman_region32_translate(&region, -clip.x, -clip.y);
		pixman_region32_intersect_rect(&region, &region, 0, 0,
			node_w, node_h);
	} else if (mica_toplevel || forced) {
		/*
		 * [mica] Clip to xdg_surface geometry when available so CSD drop
		 * shadows outside the window frame do not receive blur/Mica.
		 */
		struct wlr_xdg_toplevel *tl = blur_root ?
			wlr_xdg_toplevel_try_from_wlr_surface(blur_root) : NULL;
		if (tl && tl->base->geometry.width > 0 && tl->base->geometry.height > 0 &&
				scene_surface->surface == blur_root) {
			struct wlr_box geo = tl->base->geometry;
			pixman_region32_union_rect(&region, &region,
				geo.x - clip.x, geo.y - clip.y, geo.width, geo.height);
			pixman_region32_intersect_rect(&region, &region, 0, 0,
				node_w, node_h);
		} else {
			pixman_region32_union_rect(&region, &region, 0, 0,
				node_w, node_h);
		}
	} else {
		/*
		 * No client region (or compositor force transparency overrides
		 * partial client regions): blur behind the whole surface and let the
		 * client's alpha decide which pixels actually become glass.
		 */
		pixman_region32_union_rect(&region, &region, 0, 0,
			node_w, node_h);
	}
	if (pixman_region32_empty(&region)) {
		pixman_region32_fini(&region);
		return false;
	}

	double sx = (double)dst_box->width / node_w;
	double sy = (double)dst_box->height / node_h;

	int rects_len;
	const pixman_box32_t *rects = pixman_region32_rectangles(&region, &rects_len);
	for (int i = 0; i < rects_len; i++) {
		int x1 = (int)floor(dst_box->x + rects[i].x1 * sx);
		int y1 = (int)floor(dst_box->y + rects[i].y1 * sy);
		int x2 = (int)ceil(dst_box->x + rects[i].x2 * sx);
		int y2 = (int)ceil(dst_box->y + rects[i].y2 * sy);
		if (x1 < 0) {
			x1 = 0;
		}
		if (y1 < 0) {
			y1 = 0;
		}
		if (x2 > data->trans_width) {
			x2 = data->trans_width;
		}
		if (y2 > data->trans_height) {
			y2 = data->trans_height;
		}
		if (x2 > x1 && y2 > y1) {
			pixman_region32_union_rect(out, out, x1, y1, x2 - x1, y2 - y1);
		}
	}
	pixman_region32_fini(&region);

	return !pixman_region32_empty(out);
}

/*
 * How many pixels beyond the blur region the backdrop copy reaches. The
 * dual-kawase chain samples one texel per level, so the reach grows with the
 * radius (plus the lens displacement for thick glass). Must stay in sync with
 * the copy in scene_surface_render_blur() and with the damage expansion, or
 * the blur reads stale pixels from the previous frame.
 */
static int
blur_copy_expand(const struct wlr_scene *scene, float scale, bool apply_lens) {
	float reach = (scene->blur.radius * 2.5f + 16.0f) * scale;
	if (apply_lens && scene->blur.refraction > 0.0f) {
		float sr = scene->blur.scale_ratio > 0.0f ? scene->blur.scale_ratio : 1.0f;
		if (sr > 2.0f) {
			sr = 2.0f;
		}
		float lens = scene->blur.thickness * scale * sr *
			scene->blur.refraction * 1.25f;
		reach += lens;
	}
	int expand = (int)ceilf(reach) + 4;
	return expand > 192 ? 192 : expand;
}

static void
blur_align_src_box(struct wlr_box *box, int max_w, int max_h) {
	int x1 = box->x;
	int y1 = box->y;
	int x2 = box->x + box->width;
	int y2 = box->y + box->height;
	if (x1 < 0) {
		x1 = 0;
	}
	if (y1 < 0) {
		y1 = 0;
	}
	if (x2 > max_w) {
		x2 = max_w;
	}
	if (y2 > max_h) {
		y2 = max_h;
	}
	// Align to 64px grid so dynamic damage rects reuse the 8-slot FBO cache.
	x1 &= ~63;
	y1 &= ~63;
	x2 = (x2 + 63) & ~63;
	y2 = (y2 + 63) & ~63;
	if (x2 > max_w) {
		x2 = max_w;
	}
	if (y2 > max_h) {
		y2 = max_h;
	}
	box->x = x1;
	box->y = y1;
	box->width = x2 > x1 ? x2 - x1 : 0;
	box->height = y2 > y1 ? y2 - y1 : 0;
}

/*
 * Render the backdrop blur for `region`. `mask_texture` is optional: client
 * surfaces pass their surface texture so the client alpha shapes the glass,
 * compositor-drawn rectangles pass NULL and get a square clip.
 *
 * `mask_node_box` is the node's box in output buffer coordinates and
 * `mask_src` the normalized source box of the mask texture.
 * `glass_box` is the full unclipped blur region box for liquid-glass lens SDF.
 */
static void scene_render_blur_ex(struct wlr_scene *scene,
		struct wlr_texture *mask_texture,
		const struct wlr_box *mask_node_box,
		const struct wlr_fbox *mask_src,
		const struct wlr_box *glass_box,
		const struct render_data *data, const pixman_region32_t *region, bool apply_lens,
		bool force_opaque_mask, float corner_top_radius, float corner_bottom_radius,
		bool circular_glass) {
	if (data->capturing_blur_source) {
		return;
	}
	pixman_box32_t *extents = pixman_region32_extents((pixman_region32_t *)region);

	static int blur_debug = -1;
	if (blur_debug < 0) {
		blur_debug = env_parse_bool("WLR_SCENE_DEBUG_BLUR") ? 1 : 0;
	}
	if (blur_debug) {
		wlr_log(WLR_DEBUG, "blur: region %dx%d at %d,%d%s",
			extents->x2 - extents->x1, extents->y2 - extents->y1,
			extents->x1, extents->y1,
			mask_texture != NULL ? " (masked)" : "");
	}

	struct wlr_box box = {
		.x = extents->x1,
		.y = extents->y1,
		.width = extents->x2 - extents->x1,
		.height = extents->y2 - extents->y1,
	};

	/*
	 * Expand the copy so the blur has real pixels at the region edges; an
	 * undersized copy makes the blur fade out near the edges.
	 */
	int expand = blur_copy_expand(scene, data->scale, apply_lens);
	struct wlr_box src_box = {
		.x = box.x - expand,
		.y = box.y - expand,
		.width = box.width + 2 * expand,
		.height = box.height + 2 * expand,
	};
	blur_align_src_box(&src_box, data->trans_width, data->trans_height);
	if (src_box.width < box.width || src_box.height < box.height) {
		src_box = box;
	}

	struct wlr_render_blur_options options = {
		.src_box = src_box,
		.dst_box = box,
		.glass_box = glass_box != NULL ? *glass_box : box,
		.clip = region,
		.radius = (scene->rain.enabled
			? fmaxf(scene->blur.radius, 4.0f + scene->rain.blur_strength * 24.0f)
			: scene->blur.radius) * data->scale,
		.passes = scene->rain.enabled ? (scene->blur.passes > 0 ? scene->blur.passes : 2) : scene->blur.passes,
		.noise = scene->blur.noise,
		.brightness = scene->blur.brightness,
		.contrast = scene->blur.contrast,
		.saturation = scene->blur.saturation,
		.tint = {
			scene->blur.tint[0],
			scene->blur.tint[1],
			scene->blur.tint[2],
			scene->blur.tint[3],
		},
		.tint_strength = scene->blur.tint_strength,
		.strength = scene->rain.enabled ? fmaxf(scene->rain.blur_strength, 0.001f) : scene->blur.strength,
		.bezel = apply_lens ? scene->blur.bezel * data->scale : 0,
		.thickness = apply_lens ? scene->blur.thickness * data->scale : 0,
		.ior = apply_lens ? scene->blur.ior : 1.0f,
		.dispersion = apply_lens ? scene->blur.dispersion : 0,
		/* Pure displacement, no added brightness: always safe. */
		.refraction = apply_lens ? scene->blur.refraction : 0,
		/*
		 * A compositor-drawn rim on top of a client border looks like a
		 * second card, so the highlights are opt-in.
		 */
		.specular = (apply_lens && scene->blur.edge_highlights) ? scene->blur.specular : 0,
		.specular_saturation = (apply_lens && scene->blur.edge_highlights)
			? scene->blur.specular_saturation : 1,
		.scale_ratio = apply_lens ? scene->blur.scale_ratio : 1,
		.inner_shadow_blur = (apply_lens && scene->blur.edge_highlights)
			? scene->blur.inner_shadow_blur : 0,
		.inner_shadow_spread = scene->blur.inner_shadow_spread,
		.inner_shadow_color = {
			scene->blur.inner_shadow_color[0],
			scene->blur.inner_shadow_color[1],
			scene->blur.inner_shadow_color[2],
			(apply_lens && scene->blur.edge_highlights)
				? scene->blur.inner_shadow_color[3] : 0,
		},
		.mask_texture = mask_texture,
		/* [rain-glass] */
		.rain_enabled = scene->rain.enabled,
		.rain_time = scene->rain.time,
		.rain_intensity = scene->rain.intensity,
		.rain_drop_size = scene->rain.drop_size * data->scale,
		.rain_drop_speed = scene->rain.drop_speed,
		.force_opaque_mask = force_opaque_mask,
		/* [snow-glass] */
		.snow_enabled = scene->snow.enabled,
		.snow_time = scene->snow.time,
		.snow_intensity = scene->snow.intensity,
		.snow_frost = scene->snow.frost_strength,
		.snow_cap = scene->snow.snow_cap,
		.snow_cap_height = scene->snow.snow_cap_height * data->scale,
		/* [tahoe-glass] */
		.clear_glass = scene->blur.clear_glass,
		.adaptive_tint = scene->blur.adaptive_tint,
		.adaptive_darken = scene->blur.adaptive_darken,
		.rim_crispness = apply_lens ? scene->blur.rim_crispness : 0.0f,
		.rim_dynamic = (apply_lens && scene->blur.edge_highlights) ? scene->blur.rim_dynamic : 0.0f,
		.meniscus = (apply_lens && scene->blur.edge_highlights) ? scene->blur.meniscus : 0.0f,
		.top_sheen = scene->blur.top_sheen,
		.corner_radius = circular_glass && glass_box
			? 0.5f * fminf(glass_box->width, glass_box->height)
			: scene->blur.corner_radius * data->scale,
	};
	if (mask_texture != NULL && mask_src != NULL) {
		const struct wlr_fbox *src = mask_src;
		const struct wlr_box *surf = mask_node_box;
		if (surf != NULL && surf->width > 0 && surf->height > 0) {
			options.mask_src_box = (struct wlr_fbox){
				.x = src->x + src->width *
					(double)(box.x - surf->x) / surf->width,
				.y = src->y + src->height *
					(double)(box.y - surf->y) / surf->height,
				.width = src->width * (double)box.width / surf->width,
				.height = src->height * (double)box.height / surf->height,
			};
		} else {
			options.mask_src_box = *src;
		}
	}
	if (scene_blur_source_is_wallpaper(scene) && data->output->blur_source_valid) {
		/* [mica] sample the cached wallpaper blur at this position */
		options.source_cache_key = (uint64_t)(uintptr_t)data->output;
		options.opaque_glass = true;
	}
	options.corner_top_radius = corner_top_radius;
	options.corner_bottom_radius = corner_bottom_radius;
	wlr_render_pass_add_blur(data->render_pass, &options);
}

static void scene_render_blur(struct wlr_scene *scene,
		struct wlr_texture *mask_texture,
		const struct wlr_box *mask_node_box,
		const struct wlr_fbox *mask_src,
		const struct wlr_box *glass_box,
		const struct render_data *data, const pixman_region32_t *region, bool apply_lens,
		bool force_opaque_mask) {
	scene_render_blur_ex(scene, mask_texture, mask_node_box, mask_src, glass_box,
		data, region, apply_lens, force_opaque_mask, 0.0f, 0.0f, false);
}

/* Client surface wrapper: the client texture doubles as the alpha mask. */
static void scene_surface_render_blur(struct wlr_scene *scene,
		struct wlr_scene_surface *scene_surface,
		struct wlr_texture *mask_texture,
		const struct wlr_box *glass_box,
		const struct render_data *data, const pixman_region32_t *region,
		bool force_opaque_mask) {
	struct wlr_fbox src = scene_surface->buffer->src_box;
	if (wlr_fbox_empty(&src)) {
		src = (struct wlr_fbox){
			.width = mask_texture->width,
			.height = mask_texture->height,
		};
	}
	src.x /= mask_texture->width;
	src.y /= mask_texture->height;
	src.width /= mask_texture->width;
	src.height /= mask_texture->height;

	struct wlr_box surf = {0};
	scene_node_get_extents(&scene_surface->buffer->node, &surf);
	surf.x -= data->logical.x;
	surf.y -= data->logical.y;
	transform_output_box(&surf, data);

	/*
	 * [mica] Pure SSD windows (corner_top_radius == 0 && corner_bottom_radius > 0)
	 * and maximized toplevels have no CSD drop shadow margin inside the client
	 * buffer, so fully transparent chrome pixels (a == 0, e.g. GTK
	 * window.background: transparent or translucent sidebar/tabbar themes) still
	 * belong to the Mica backdrop and must not be discarded by the client alpha
	 * mask. CSD windows (corner_top_radius > 0) keep mask_texture and clip the
	 * blur pass to their rounded corners so CSD drop-shadow triangles inside
	 * xdg_surface geometry do not bleed out as sharp corners.
	 */
	struct wlr_surface *root = wlr_surface_get_root_surface(scene_surface->surface);
	struct wlr_scene_tree *round_tree =
		find_bottom_corner_tree(&scene_surface->buffer->node);
	float corner_top_radius = 0.0f;
	float corner_bottom_radius = 0.0f;
	if (round_tree != NULL && scene_surface->surface == root) {
		float rscale = data->output->output->scale;
		corner_top_radius = (float)round_tree->corner_top_radius * rscale;
		corner_bottom_radius = (float)round_tree->corner_bottom_radius * rscale;
	}
	struct wlr_texture *blur_mask = mask_texture;
	if (scene_blur_source_is_wallpaper(scene) && data->output->blur_source_valid) {
		struct wlr_xdg_toplevel *tl = root ?
			wlr_xdg_toplevel_try_from_wlr_surface(root) : NULL;
		bool is_ssd_round = round_tree != NULL &&
			round_tree->corner_top_radius == 0 &&
			round_tree->corner_bottom_radius > 0;
		if (is_ssd_round || (tl != NULL && tl->current.maximized)) {
			blur_mask = NULL;
		}
	}
	/* [tahoe-glass] Mark maximized/fullscreen/tiled toplevels as squared
	 * (corner_top_radius = -1) so Tahoe Clear does not apply rounded corners
	 * or a top-edge glass rim right underneath a squared SSD titlebar. */
	struct wlr_xdg_toplevel *tahoe_tl = root ?
		wlr_xdg_toplevel_try_from_wlr_surface(root) : NULL;
	if (tahoe_tl != NULL && corner_top_radius <= 0.5f && corner_bottom_radius <= 0.5f &&
			(tahoe_tl->current.maximized || tahoe_tl->current.fullscreen ||
				tahoe_tl->current.tiled != 0)) {
		corner_top_radius = -1.0f;
	}
	// Only explicitly circular layer surfaces override the global glass radius.
	struct wlr_layer_surface_v1 *layer =
		wlr_layer_surface_v1_try_from_wlr_surface(scene_surface->surface);
	bool circular_glass = layer && layer->namespace &&
		strcmp(layer->namespace, "dms:osd-circle") == 0;
	scene_render_blur_ex(scene, blur_mask, &surf, &src, glass_box, data, region,
		true, force_opaque_mask, corner_top_radius, corner_bottom_radius, circular_glass);
}

/*
 * Expand frame damage only around the damaged subset of each blurred surface
 * (damage-scoped blur) rather than repainting the entire window/panel.
 *
 * If damage `D` touches `blur_region ± expand`, only `affected = (D ± expand)
 * ∩ blur_region` changes visually, and `scene_render_blur()` will copy
 * `extents(affected) ± expand` aligned to 64px. Unioning that exact needed box
 * guarantees fresh backdrop pixels with minimal GPU work.
 */
static void scene_output_expand_blur_damage(struct wlr_scene_output *scene_output,
		struct render_list_entry *list, int list_len, struct render_data *data) {
	scene_output->scene->rain_skip_blur_len = 0;
	scene_output->scene->rain_blurred_len = 0;
	if (!scene_has_backdrop_effect(scene_output->scene) ||
			pixman_region32_empty(&data->damage)) {
		return;
	}

	/* [force-transparency] skip redundant blur/rain passes on toplevel windows fully covered
	 * by another force-transparent toplevel above them (list[] is top-to-bottom) */
	if (scene_output->scene->rain.enabled && scene_output->scene->blur.force_transparency) {
		pixman_region32_t covered;
		pixman_region32_init(&covered);
		for (int i = 0; i < list_len; i++) {
			struct wlr_scene_node *node = list[i].node;
			if (node->type != WLR_SCENE_NODE_BUFFER || scene_node_transform_opacity(node) < 0.99f) {
				continue;
			}
			struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
			struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(sb);
			if (!ss || !ss->surface) {
				continue;
			}
			struct wlr_surface *rs = wlr_surface_get_root_surface(ss->surface);
			if (!rs || ss->surface != rs) {
				continue;
			}
			struct wlr_box dbox;
			scene_node_get_extents(node, &dbox);
			dbox.x -= data->logical.x;
			dbox.y -= data->logical.y;
			transform_output_box(&dbox, data);
			if (!scene_surface_is_force_transparent(scene_output->scene, ss, data, &dbox)) {
				continue;
			}
			pixman_region32_t self_reg;
			pixman_region32_init_rect(&self_reg, dbox.x, dbox.y, dbox.width, dbox.height);
			pixman_region32_intersect_rect(&self_reg, &self_reg, 0, 0, data->trans_width, data->trans_height);
			pixman_region32_t uncovered;
			pixman_region32_init(&uncovered);
			pixman_region32_subtract(&uncovered, &self_reg, &covered);
			if (pixman_region32_empty(&uncovered)) {
				if (!scene_rain_root_is_occluded(scene_output->scene, rs) &&
						scene_output->scene->rain_skip_blur_len < 32) {
					scene_output->scene->rain_skip_blur_roots[scene_output->scene->rain_skip_blur_len++] = rs;
				}
			} else {
				pixman_region32_union(&covered, &covered, &self_reg);
			}
			pixman_region32_fini(&uncovered);
			pixman_region32_fini(&self_reg);
		}
		pixman_region32_fini(&covered);
	}

	/*
	 * [mica] The wallpaper blur does not depend on what moves behind a
	 * blurred surface, so the damage needs no expansion (rain/snow still
	 * refract the live backdrop and keep the expansion).
	 */
	if (scene_blur_source_is_wallpaper(scene_output->scene) &&
			scene_output->blur_source_valid &&
			!scene_output->scene->rain.enabled &&
			!scene_output->scene->snow.enabled) {
		return;
	}

	/*
	 * [tahoe-glass] Expand damage to the full blur_reg ± expand (aligned to
	 * 64px) whenever damage touches a live-backdrop glass node's sampling
	 * footprint, iterating to a fixed point for neighboring glass nodes.
	 * Partial-damage sub-rects cause scene_render_blur() to copy src_box
	 * outside data->damage, reading stale already-composited glass pixels
	 * from the previous frame and leaving vertical/horizontal tile seams.
	 */
	bool expanded = true;
	for (int pass = 0; pass < 4 && expanded; pass++) {
		expanded = false;
	for (int i = 0; i < list_len; i++) {
		struct wlr_scene_node *node = list[i].node;
		if (scene_node_transform_opacity(node) < 0.99f) {
			continue;
		}
		pixman_region32_t blur_reg;
		pixman_region32_init(&blur_reg);
		int expand = 0;
		bool has_blur = false;

		if (node->type == WLR_SCENE_NODE_RECT) {
			struct wlr_scene_rect *scene_rect =
				wlr_scene_rect_from_node(node);
			if (scene_rect->backdrop_blur) {
				struct wlr_box rect_box;
				scene_node_get_extents(node, &rect_box);
				rect_box.x -= data->logical.x;
				rect_box.y -= data->logical.y;
				transform_output_box(&rect_box, data);

				expand = blur_copy_expand(scene_output->scene,
					data->scale, true);
				pixman_region32_union_rect(&blur_reg, &blur_reg,
					rect_box.x, rect_box.y,
					rect_box.width, rect_box.height);
				has_blur = true;
			}
		} else if (node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *scene_buffer =
				wlr_scene_buffer_from_node(node);
			struct wlr_scene_surface *scene_surface =
				wlr_scene_surface_try_from_buffer(scene_buffer);
			if (scene_surface == NULL) {
				if (scene_buffer->backdrop_blur) {
					struct wlr_box buf_box;
					scene_node_get_extents(node, &buf_box);
					buf_box.x -= data->logical.x;
					buf_box.y -= data->logical.y;
					transform_output_box(&buf_box, data);

					expand = blur_copy_expand(scene_output->scene,
						data->scale, false);
					pixman_region32_union_rect(&blur_reg, &blur_reg,
						buf_box.x, buf_box.y,
						buf_box.width, buf_box.height);
					has_blur = true;
				}
			} else {
				struct wlr_box dst_box;
				scene_node_get_extents(node, &dst_box);
				dst_box.x -= data->logical.x;
				dst_box.y -= data->logical.y;
				transform_output_box(&dst_box, data);

				if (scene_surface_blur_region(scene_output->scene,
						scene_surface, data, &dst_box, &blur_reg)) {
					expand = blur_copy_expand(scene_output->scene,
						data->scale, true);
					has_blur = true;
				}
			}
		}

		if (has_blur) {
			pixman_region32_intersect_rect(&blur_reg, &blur_reg,
				0, 0, data->trans_width, data->trans_height);
			if (!pixman_region32_empty(&blur_reg)) {
				pixman_box32_t *be = pixman_region32_extents(&blur_reg);
				pixman_region32_t probe;
				pixman_region32_init_rect(&probe,
					be->x1 - expand, be->y1 - expand,
					(be->x2 - be->x1) + 2 * expand,
					(be->y2 - be->y1) + 2 * expand);
				pixman_region32_intersect(&probe, &probe, &data->damage);
				if (!pixman_region32_empty(&probe)) {
					struct wlr_box needed_box = {
						.x = be->x1 - expand,
						.y = be->y1 - expand,
						.width = (be->x2 - be->x1) + 2 * expand,
						.height = (be->y2 - be->y1) + 2 * expand,
					};
					blur_align_src_box(&needed_box,
						data->trans_width, data->trans_height);
					if (needed_box.width > 0 && needed_box.height > 0) {
						pixman_box32_t nb = {
							.x1 = needed_box.x,
							.y1 = needed_box.y,
							.x2 = needed_box.x + needed_box.width,
							.y2 = needed_box.y + needed_box.height,
						};
						if (pixman_region32_contains_rectangle(
								&data->damage, &nb) != PIXMAN_REGION_IN) {
							pixman_region32_union_rect(&data->damage,
								&data->damage, needed_box.x, needed_box.y,
								needed_box.width, needed_box.height);
							expanded = true;
						}
					}
				}
				pixman_region32_fini(&probe);
			}
		}
		pixman_region32_fini(&blur_reg);
	}
	}
}

void wlr_scene_set_blur_options(struct wlr_scene *scene,
		const struct wlr_scene_blur_options *options) {
	scene->blur = *options;
	scene->blur_source_gen++;

	/*
	 * Direct scanout bypasses the effects pipeline. Blurred surfaces need
	 * composition, and toggling scanout on/off around them causes visible
	 * flicker, so keep composition on while blur is enabled.
	 */
	/* [force-transparency] */
	bool ft_active = options->force_transparency && options->force_opacity < 0.995f;
	scene->calculate_visibility = !(scene->paper.enabled || ft_active);
	if (options->passes > 0 || ft_active) {
		scene->direct_scanout = false;
	}

	struct wlr_scene_output *output;
	wl_list_for_each(output, &scene->outputs, link) {
		wlr_damage_ring_add_whole(&output->damage_ring);
		wlr_output_schedule_frame(output->output);
	}
}

static void scene_node_update(struct wlr_scene_node *node,
		pixman_region32_t *damage);

void scene_node_damage(struct wlr_scene_node *node,
		const pixman_region32_t *region) {
	pixman_region32_t damage;
	pixman_region32_init(&damage);

	double h_scale, v_scale;
	scene_node_get_scale(node, &h_scale, &v_scale);
	wlr_region_scale_xy(&damage, region, h_scale, v_scale);

	int x, y;
	if (wlr_scene_node_coords(node, &x, &y)) {
		pixman_region32_translate(&damage, x, y);
	}

	/* scene_node_update() takes ownership of the region */
	scene_node_update(node, &damage);
}

static void scene_output_damage(struct wlr_scene_output *scene_output,
		const pixman_region32_t *damage) {
	struct wlr_output *output = scene_output->output;

	pixman_region32_t clipped;
	pixman_region32_init(&clipped);
	pixman_region32_intersect_rect(&clipped, damage, 0, 0, output->width, output->height);

	if (!pixman_region32_empty(&clipped)) {
		wlr_output_schedule_frame(scene_output->output);
		wlr_damage_ring_add(&scene_output->damage_ring, &clipped);

		pixman_region32_union(&scene_output->pending_commit_damage,
			&scene_output->pending_commit_damage, &clipped);
	}

	pixman_region32_fini(&clipped);
}

static void scene_output_damage_whole(struct wlr_scene_output *scene_output) {
	struct wlr_output *output = scene_output->output;

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, 0, 0, output->width, output->height);
	scene_output_damage(scene_output, &damage);
	pixman_region32_fini(&damage);
}

static void scene_damage_outputs(struct wlr_scene *scene, const pixman_region32_t *damage) {
	if (pixman_region32_empty(damage)) {
		return;
	}

	struct wlr_scene_output *scene_output;
	wl_list_for_each(scene_output, &scene->outputs, link) {
		pixman_region32_t output_damage;
		pixman_region32_init(&output_damage);
		pixman_region32_copy(&output_damage, damage);
		pixman_region32_translate(&output_damage,
			-scene_output->x, -scene_output->y);
		scale_region(&output_damage, scene_output->output->scale, true);
		output_to_buffer_coords(&output_damage, scene_output->output);
		scene_output_damage(scene_output, &output_damage);
		pixman_region32_fini(&output_damage);
	}
}

static void update_node_update_outputs(struct wlr_scene_node *node,
		struct wl_list *outputs, struct wlr_scene_output *ignore,
		struct wlr_scene_output *force) {
	if (node->type != WLR_SCENE_NODE_BUFFER) {
		return;
	}

	struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

	uint32_t largest_overlap = 0;
	struct wlr_scene_output *old_primary_output = scene_buffer->primary_output;
	scene_buffer->primary_output = NULL;

	size_t count = 0;
	uint64_t active_outputs = 0;

	if (!pixman_region32_empty(&node->visible)) {
		struct wlr_scene_output *scene_output;

		// Compute the region covered by all outputs, then intersect with the
		// node's visible region
		pixman_region32_t visible;
		pixman_region32_init(&visible);
		wl_list_for_each(scene_output, outputs, link) {
			int width, height;
			wlr_output_effective_resolution(scene_output->output, &width, &height);
			pixman_region32_union_rect(&visible, &visible,
				scene_output->x, scene_output->y, width, height);
		}
		pixman_region32_intersect(&visible, &visible, &node->visible);
		uint32_t visible_area = region_area(&visible);
		pixman_region32_fini(&visible);

		// let's update the outputs in two steps:
		//  - the primary outputs
		//  - the enter/leave signals
		// This ensures that the enter/leave signals can rely on the primary output
		// to have a reasonable value. Otherwise, they may get a value that's in
		// the middle of a calculation.
		wl_list_for_each(scene_output, outputs, link) {
			if (scene_output == ignore) {
				continue;
			}

			if (!scene_output->output->enabled) {
				continue;
			}

			struct wlr_box output_box = {
				.x = scene_output->x,
				.y = scene_output->y,
			};
			wlr_output_effective_resolution(scene_output->output,
				&output_box.width, &output_box.height);

			pixman_region32_t intersection;
			pixman_region32_init(&intersection);
			pixman_region32_intersect_rect(&intersection, &node->visible,
				output_box.x, output_box.y, output_box.width, output_box.height);
			uint32_t overlap = region_area(&intersection);
			pixman_region32_fini(&intersection);

			// If the overlap accounts for 10% of the visible node area or less,
			// ignore this output
			if (overlap > 0.1 * visible_area) {
				if (overlap >= largest_overlap) {
					largest_overlap = overlap;
					scene_buffer->primary_output = scene_output;
				}

				active_outputs |= 1ull << scene_output->index;
				count++;
			}
		}
	}

	// if there are active outputs on this node, we should always have a primary
	// output
	assert(!active_outputs || scene_buffer->primary_output);

	// Skip output update event if nothing was updated
	if (scene_buffer->active_outputs == active_outputs &&
			(!force || ((1ull << force->index) & ~active_outputs)) &&
			old_primary_output == scene_buffer->primary_output) {
		return;
	}

	struct wlr_scene_output *outputs_array[64];
	struct wlr_scene_outputs_update_event event = {
		.active = outputs_array,
		.size = count,
	};

	size_t i = 0;
	struct wlr_scene_output *scene_output;
	wl_list_for_each(scene_output, outputs, link) {
		if (~active_outputs & (1ull << scene_output->index)) {
			continue;
		}

		assert(i < count);
		outputs_array[i++] = scene_output;
	}

	scene_buffer->active_outputs = active_outputs;
	wl_signal_emit_mutable(&scene_buffer->events.outputs_update, &event);
}

#if WLR_HAS_XWAYLAND
static struct wlr_xwayland_surface *scene_node_try_get_managed_xwayland_surface(
		struct wlr_scene_node *node) {
	if (node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}

	struct wlr_scene_buffer *buffer_node = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *surface_node = wlr_scene_surface_try_from_buffer(buffer_node);
	if (!surface_node) {
		return NULL;
	}

	struct wlr_xwayland_surface *xwayland_surface =
		wlr_xwayland_surface_try_from_wlr_surface(surface_node->surface);
	if (!xwayland_surface || xwayland_surface->override_redirect) {
		return NULL;
	}

	return xwayland_surface;
}

static void restack_xwayland_surface(struct wlr_scene_node *node,
		struct wlr_box *box, struct scene_update_data *data) {
	struct wlr_xwayland_surface *xwayland_surface =
		scene_node_try_get_managed_xwayland_surface(node);
	if (!xwayland_surface) {
		return;
	}

	// ensure this node is entirely inside the update region. If not, we can't
	// restack this node since we're not considering the whole thing.
	if (wlr_box_contains_box(&data->update_box, box)) {
		if (data->restack_above) {
			wlr_xwayland_surface_restack(xwayland_surface, data->restack_above, XCB_STACK_MODE_BELOW);
		} else {
			wlr_xwayland_surface_restack(xwayland_surface, NULL, XCB_STACK_MODE_ABOVE);
		}
	}

	data->restack_above = xwayland_surface;
}
#endif

static bool scene_node_update_iterator(struct wlr_scene_node *node, void *_data) {
	struct scene_update_data *data = _data;

	struct wlr_box extents;
	scene_node_get_extents(node, &extents);

	pixman_region32_subtract(&node->visible, &node->visible, data->update_region);
	pixman_region32_union(&node->visible, &node->visible, data->visible);
	pixman_region32_intersect_rect(&node->visible, &node->visible,
		extents.x, extents.y, extents.width, extents.height);

	if (data->calculate_visibility) {
		pixman_region32_t opaque;
		pixman_region32_init(&opaque);
		scene_node_opaque_region(node, &opaque);
		pixman_region32_subtract(data->visible, data->visible, &opaque);
		pixman_region32_fini(&opaque);
	}

	update_node_update_outputs(node, data->outputs, NULL, NULL);
#if WLR_HAS_XWAYLAND
	if (data->restack_xwayland_surfaces) {
		restack_xwayland_surface(node, &extents, data);
	}
#endif

	return false;
}

static void scene_node_visibility(struct wlr_scene_node *node,
		pixman_region32_t *visible) {
	if (!node->enabled) {
		return;
	}

	if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_visibility(child, visible);
		}
		return;
	}

	pixman_region32_union(visible, visible, &node->visible);
}

static void scene_node_boundary_region(struct wlr_scene_node *node,
		pixman_region32_t *visible) {
	if (!node->enabled) {
		return;
	}

	if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_boundary_region(child, visible);
		}
		return;
	}

	struct wlr_box extents;
	scene_node_get_extents(node, &extents);
	pixman_region32_union_rect(visible, visible, extents.x, extents.y,
		extents.width, extents.height);
}

static void scene_update_region(struct wlr_scene *scene,
		const pixman_region32_t *update_region) {
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	pixman_region32_copy(&visible, update_region);

	struct pixman_box32 *region_box = pixman_region32_extents(update_region);
	struct scene_update_data data = {
		.visible = &visible,
		.update_region = update_region,
		.update_box = {
			.x = region_box->x1,
			.y = region_box->y1,
			.width = region_box->x2 - region_box->x1,
			.height = region_box->y2 - region_box->y1,
		},
		.outputs = &scene->outputs,
		.calculate_visibility = scene->calculate_visibility,
		.restack_xwayland_surfaces = scene->restack_xwayland_surfaces,
	};

	// update node visibility and output enter/leave events
	scene_nodes_in_box(&scene->tree.node, &data.update_box, scene_node_update_iterator, &data);

	pixman_region32_fini(&visible);
}

static void scene_node_cleanup_when_disabled(struct wlr_scene_node *node,
		bool xwayland_restack, struct wl_list *outputs) {
	if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			if (!child->enabled) {
				continue;
			}

			scene_node_cleanup_when_disabled(child, xwayland_restack, outputs);
		}
		return;
	}

	pixman_region32_clear(&node->visible);
	update_node_update_outputs(node, outputs, NULL, NULL);

#if WLR_HAS_XWAYLAND
	if (xwayland_restack) {
		struct wlr_xwayland_surface *xwayland_surface =
			scene_node_try_get_managed_xwayland_surface(node);
		if (!xwayland_surface) {
			return;
		}

		wlr_xwayland_surface_restack(xwayland_surface, NULL, XCB_STACK_MODE_BELOW);
	}
#endif
}

/**
 * Updates the nodes visibility, xwayland restacking, send leave/enter events
 * and damages the screen. The damage region is used to not only damage the
 * screen, but to direct the update logic to only update certain parts of the
 * screen and not the whole thing. If a NULL damage is given, the damage is
 * assumed to be the previous nodes visibility.
 *
 * Currently, the only usage for an explicit damage is for update scenarios where
 * the scene node might be enabled/disabled. If the scene node is disabled, the
 * update logic will ignore the node. This is normally desirable as most update
 * scenarios like updating the color or whatever. However, it's not what we want
 * when disabling the node. Note that reparenting the node could lead to the node
 * being reparented to a disabled super tree.
 */
static void scene_node_update(struct wlr_scene_node *node,
		pixman_region32_t *damage) {
	struct wlr_scene *scene = scene_node_get_root(node);
	scene_node_mark_blur_source_dirty(node);

	int x, y;
	if (!wlr_scene_node_coords(node, &x, &y)) {
		// We assume explicit damage on a disabled tree means the node was just
		// disabled.
		if (damage) {
			scene_node_cleanup_when_disabled(node, scene->restack_xwayland_surfaces, &scene->outputs);

			scene_update_region(scene, damage);
			scene_damage_outputs(scene, damage);
			pixman_region32_fini(damage);
		}

		return;
	}

	pixman_region32_t visible;
	if (!damage) {
		pixman_region32_init(&visible);
		scene_node_visibility(node, &visible);
		damage = &visible;
	}

	pixman_region32_t update_region;
	pixman_region32_init(&update_region);
	pixman_region32_copy(&update_region, damage);
	scene_node_boundary_region(node, &update_region);

	scene_update_region(scene, &update_region);
	pixman_region32_fini(&update_region);

	scene_node_visibility(node, damage);
	scene_damage_outputs(scene, damage);
	pixman_region32_fini(damage);
}

struct wlr_scene_rect *wlr_scene_rect_create(struct wlr_scene_tree *parent,
		int width, int height, const float color[static 4]) {
	assert(parent);
	assert(width >= 0 && height >= 0);

	struct wlr_scene_rect *scene_rect = calloc(1, sizeof(*scene_rect));
	if (scene_rect == NULL) {
		return NULL;
	}
	scene_node_init(&scene_rect->node, WLR_SCENE_NODE_RECT, parent);

	scene_rect->width = width;
	scene_rect->height = height;
	memcpy(scene_rect->color, color, sizeof(scene_rect->color));

	scene_node_update(&scene_rect->node, NULL);

	return scene_rect;
}

void wlr_scene_rect_set_size(struct wlr_scene_rect *rect, int width, int height) {
	if (rect->width == width && rect->height == height) {
		return;
	}

	assert(width >= 0 && height >= 0);

	rect->width = width;
	rect->height = height;

	scene_node_invalidate_layout(&rect->node);
	scene_node_invalidate_bounding_box(&rect->node);
	scene_node_update(&rect->node, NULL);
}

void wlr_scene_rect_set_color(struct wlr_scene_rect *rect, const float color[static 4]) {
	if (memcmp(rect->color, color, sizeof(rect->color)) == 0) {
		return;
	}

	memcpy(rect->color, color, sizeof(rect->color));
	scene_node_update(&rect->node, NULL);
}

void wlr_scene_tree_set_blur_source(struct wlr_scene_tree *tree, bool enabled) {
	if (tree->blur_source == enabled) {
		return;
	}
	tree->blur_source = enabled;
	struct wlr_scene *scene = scene_node_get_root(&tree->node);
	scene->blur_source_gen++;
	struct wlr_scene_output *output;
	wl_list_for_each(output, &scene->outputs, link) {
		wlr_damage_ring_add_whole(&output->damage_ring);
		wlr_output_schedule_frame(output->output);
	}
}

void wlr_scene_rect_set_backdrop_blur(struct wlr_scene_rect *rect, bool enabled) {
	if (rect->backdrop_blur == enabled) {
		return;
	}

	rect->backdrop_blur = enabled;
	scene_node_update(&rect->node, NULL);
}

void wlr_scene_buffer_set_backdrop_blur(struct wlr_scene_buffer *scene_buffer, bool enabled) {
	if (scene_buffer->backdrop_blur == enabled) {
		return;
	}

	scene_buffer->backdrop_blur = enabled;
	scene_node_update(&scene_buffer->node, NULL);
}

static void scene_buffer_handle_buffer_release(struct wl_listener *listener,
		void *data) {
	struct wlr_scene_buffer *scene_buffer =
		wl_container_of(listener, scene_buffer, buffer_release);

	scene_buffer->buffer = NULL;
	wl_list_remove(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->buffer_release.link);
}

static void scene_buffer_set_buffer(struct wlr_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer) {
	scene_node_invalidate_layout(&scene_buffer->node);
	scene_node_invalidate_bounding_box(&scene_buffer->node);

	wl_list_remove(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->buffer_release.link);
	if (scene_buffer->own_buffer) {
		wlr_buffer_unlock(scene_buffer->buffer);
	}
	scene_buffer->buffer = NULL;
	scene_buffer->own_buffer = false;
	scene_buffer->buffer_width = scene_buffer->buffer_height = 0;
	scene_buffer->buffer_is_opaque = false;

	if (!buffer) {
		return;
	}

	scene_buffer->own_buffer = true;
	scene_buffer->buffer = wlr_buffer_lock(buffer);
	scene_buffer->buffer_width = buffer->width;
	scene_buffer->buffer_height = buffer->height;
	scene_buffer->buffer_is_opaque = wlr_buffer_is_opaque(buffer);

	scene_buffer->buffer_release.notify = scene_buffer_handle_buffer_release;
	wl_signal_add(&buffer->events.release, &scene_buffer->buffer_release);
}

static void scene_buffer_handle_renderer_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_scene_buffer *scene_buffer = wl_container_of(listener, scene_buffer, renderer_destroy);
	scene_buffer_set_texture(scene_buffer, NULL);
}

static void scene_buffer_set_texture(struct wlr_scene_buffer *scene_buffer,
		struct wlr_texture *texture) {
	wl_list_remove(&scene_buffer->renderer_destroy.link);
	wlr_texture_destroy(scene_buffer->texture);
	scene_buffer->texture = texture;

	if (texture != NULL) {
		scene_buffer->renderer_destroy.notify = scene_buffer_handle_renderer_destroy;
		wl_signal_add(&texture->renderer->events.destroy, &scene_buffer->renderer_destroy);
	} else {
		wl_list_init(&scene_buffer->renderer_destroy.link);
	}
}

static void scene_buffer_set_wait_timeline(struct wlr_scene_buffer *scene_buffer,
		struct wlr_drm_syncobj_timeline *timeline, uint64_t point) {
	wlr_drm_syncobj_timeline_unref(scene_buffer->wait_timeline);
	if (timeline != NULL) {
		scene_buffer->wait_timeline = wlr_drm_syncobj_timeline_ref(timeline);
		scene_buffer->wait_point = point;
	} else {
		scene_buffer->wait_timeline = NULL;
		scene_buffer->wait_point = 0;
	}
}

struct wlr_scene_buffer *wlr_scene_buffer_create(struct wlr_scene_tree *parent,
		struct wlr_buffer *buffer) {
	struct wlr_scene_buffer *scene_buffer = calloc(1, sizeof(*scene_buffer));
	if (scene_buffer == NULL) {
		return NULL;
	}
	assert(parent);
	scene_node_init(&scene_buffer->node, WLR_SCENE_NODE_BUFFER, parent);

	wl_signal_init(&scene_buffer->events.outputs_update);
	wl_signal_init(&scene_buffer->events.output_sample);
	wl_signal_init(&scene_buffer->events.frame_done);

	pixman_region32_init(&scene_buffer->opaque_region);
	wl_list_init(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->renderer_destroy.link);
	scene_buffer->opacity = 1;

	scene_buffer_set_buffer(scene_buffer, buffer);
	scene_node_update(&scene_buffer->node, NULL);

	return scene_buffer;
}

void wlr_scene_buffer_set_buffer_with_options(struct wlr_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer, const struct wlr_scene_buffer_set_buffer_options *options) {
	const struct wlr_scene_buffer_set_buffer_options default_options = {0};
	if (options == NULL) {
		options = &default_options;
	}
	scene_node_mark_blur_source_dirty(&scene_buffer->node);

	// specifying a region for a NULL buffer doesn't make sense. We need to know
	// about the buffer to scale the buffer local coordinates down to scene
	// coordinates.
	assert(buffer || !options->damage);

	bool mapped = buffer != NULL;
	bool prev_mapped = scene_buffer->buffer != NULL || scene_buffer->texture != NULL;

	if (!mapped && !prev_mapped) {
		// unmapping already unmapped buffer - noop
		return;
	}

	// if this node used to not be mapped or its previous displayed
	// buffer region will be different from what the new buffer would
	// produce we need to update the node.
	bool update = mapped != prev_mapped;
	if (buffer != NULL && scene_buffer->dst_width == 0 && scene_buffer->dst_height == 0) {
		update = update || scene_buffer->buffer_width != buffer->width ||
			scene_buffer->buffer_height != buffer->height;
	}

	// If this is a buffer change, check if it's a single pixel buffer.
	// Cache that so we can still apply rendering optimisations even when
	// the original buffer has been freed after texture upload.
	if (buffer != scene_buffer->buffer) {
		scene_buffer->is_single_pixel_buffer = false;
		struct wlr_client_buffer *client_buffer = NULL;
		if (buffer != NULL) {
			client_buffer = wlr_client_buffer_get(buffer);
		}
		if (client_buffer != NULL && client_buffer->source != NULL) {
			struct wlr_single_pixel_buffer_v1 *single_pixel_buffer =
				wlr_single_pixel_buffer_v1_try_from_buffer(client_buffer->source);
			if (single_pixel_buffer != NULL) {
				scene_buffer->is_single_pixel_buffer = true;
				scene_buffer->single_pixel_buffer_color[0] = single_pixel_buffer->r;
				scene_buffer->single_pixel_buffer_color[1] = single_pixel_buffer->g;
				scene_buffer->single_pixel_buffer_color[2] = single_pixel_buffer->b;
				scene_buffer->single_pixel_buffer_color[3] = single_pixel_buffer->a;
			}
		}
	}

	scene_buffer_set_buffer(scene_buffer, buffer);
	scene_buffer_set_texture(scene_buffer, NULL);
	scene_buffer_set_wait_timeline(scene_buffer,
		options->wait_timeline, options->wait_point);

	if (update) {
		scene_node_update(&scene_buffer->node, NULL);
		// updating the node will already damage the whole node for us. Return
		// early to not damage again
		return;
	}

	int lx, ly;
	if (!wlr_scene_node_coords(&scene_buffer->node, &lx, &ly)) {
		return;
	}

	pixman_region32_t fallback_damage;
	pixman_region32_init_rect(&fallback_damage, 0, 0, buffer->width, buffer->height);
	const pixman_region32_t *damage = options->damage;
	if (!damage) {
		damage = &fallback_damage;
	}

	struct wlr_fbox box = scene_buffer->src_box;
	if (wlr_fbox_empty(&box)) {
		box.x = 0;
		box.y = 0;
		box.width = buffer->width;
		box.height = buffer->height;
	}

	wlr_fbox_transform(&box, &box, scene_buffer->transform,
		buffer->width, buffer->height);

	double h_scale, v_scale;
	scene_node_get_scale(&scene_buffer->node, &h_scale, &v_scale);

	float scale_x, scale_y;
	if (scene_buffer->dst_width || scene_buffer->dst_height) {
		scale_x = scene_buffer->dst_width / box.width;
		scale_y = scene_buffer->dst_height / box.height;
	} else {
		scale_x = buffer->width / box.width;
		scale_y = buffer->height / box.height;
	}
	scale_x *= h_scale;
	scale_y *= v_scale;

	pixman_region32_t trans_damage;
	pixman_region32_init(&trans_damage);
	wlr_region_transform(&trans_damage, damage,
		scene_buffer->transform, buffer->width, buffer->height);
	pixman_region32_intersect_rect(&trans_damage, &trans_damage,
		box.x, box.y, box.width, box.height);
	pixman_region32_translate(&trans_damage, -box.x, -box.y);

	struct wlr_scene *scene = scene_node_get_root(&scene_buffer->node);
	struct wlr_scene_output *scene_output;
	wl_list_for_each(scene_output, &scene->outputs, link) {
		float output_scale = scene_output->output->scale;
		float output_scale_x = output_scale * scale_x;
		float output_scale_y = output_scale * scale_y;
		pixman_region32_t output_damage;
		pixman_region32_init(&output_damage);
		wlr_region_scale_xy(&output_damage, &trans_damage,
			output_scale_x, output_scale_y);

		// One output pixel will match (buffer_scale_x)x(buffer_scale_y) buffer pixels.
		// If the buffer is upscaled on the given axis (output_scale_* > 1.0,
		// buffer_scale_* < 1.0), its contents will bleed into adjacent
		// (ceil(output_scale_* / 2)) output pixels because of linear filtering.
		// Additionally, if the buffer is downscaled (output_scale_* < 1.0,
		// buffer_scale_* > 1.0), and one output pixel matches a non-integer number of
		// buffer pixels, its contents will bleed into neighboring output pixels.
		// Handle both cases by computing buffer_scale_{x,y} and checking if they are
		// integer numbers; ceilf() is used to ensure that the distance is at least 1.
		float buffer_scale_x = 1.0f / output_scale_x;
		float buffer_scale_y = 1.0f / output_scale_y;
		int dist_x = floor(buffer_scale_x) != buffer_scale_x ?
			(int)ceilf(output_scale_x / 2.0f) : 0;
		int dist_y = floor(buffer_scale_y) != buffer_scale_y ?
			(int)ceilf(output_scale_y / 2.0f) : 0;
		// TODO: expand with per-axis distances
		wlr_region_expand(&output_damage, &output_damage,
			dist_x >= dist_y ? dist_x : dist_y);

		pixman_region32_t cull_region;
		pixman_region32_init(&cull_region);
		pixman_region32_copy(&cull_region, &scene_buffer->node.visible);
		scale_region(&cull_region, output_scale, true);
		pixman_region32_translate(&cull_region,
			-(int)round(lx * output_scale), -(int)round(ly * output_scale));
		pixman_region32_intersect(&output_damage, &output_damage, &cull_region);
		pixman_region32_fini(&cull_region);

		pixman_region32_translate(&output_damage,
			(int)round((lx - scene_output->x) * output_scale),
			(int)round((ly - scene_output->y) * output_scale));
		output_to_buffer_coords(&output_damage, scene_output->output);
		scene_output_damage(scene_output, &output_damage);
		pixman_region32_fini(&output_damage);
	}

	pixman_region32_fini(&trans_damage);
	pixman_region32_fini(&fallback_damage);
}

void wlr_scene_buffer_set_buffer_with_damage(struct wlr_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer, const pixman_region32_t *damage) {
	const struct wlr_scene_buffer_set_buffer_options options = {
		.damage = damage,
	};
	wlr_scene_buffer_set_buffer_with_options(scene_buffer, buffer, &options);
}

void wlr_scene_buffer_set_buffer(struct wlr_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer)  {
	wlr_scene_buffer_set_buffer_with_options(scene_buffer, buffer, NULL);
}

void wlr_scene_buffer_set_opaque_region(struct wlr_scene_buffer *scene_buffer,
		const pixman_region32_t *region) {
	if (pixman_region32_equal(&scene_buffer->opaque_region, region)) {
		return;
	}

	pixman_region32_copy(&scene_buffer->opaque_region, region);

	int x, y;
	if (!wlr_scene_node_coords(&scene_buffer->node, &x, &y)) {
		return;
	}

	pixman_region32_t update_region;
	pixman_region32_init(&update_region);
	scene_node_boundary_region(&scene_buffer->node, &update_region);
	scene_update_region(scene_node_get_root(&scene_buffer->node), &update_region);
	pixman_region32_fini(&update_region);
}

void wlr_scene_buffer_set_source_box(struct wlr_scene_buffer *scene_buffer,
		const struct wlr_fbox *box) {
	if (wlr_fbox_equal(&scene_buffer->src_box, box)) {
		return;
	}

	if (box != NULL) {
		assert(box->x >= 0 && box->y >= 0 && box->width >= 0 && box->height >= 0);
		scene_buffer->src_box = *box;
	} else {
		scene_buffer->src_box = (struct wlr_fbox){0};
	}

	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_dest_size(struct wlr_scene_buffer *scene_buffer,
		int width, int height) {
	if (scene_buffer->dst_width == width && scene_buffer->dst_height == height) {
		return;
	}

	assert(width >= 0 && height >= 0);
	scene_buffer->dst_width = width;
	scene_buffer->dst_height = height;

	scene_node_invalidate_layout(&scene_buffer->node);
	scene_node_invalidate_bounding_box(&scene_buffer->node);
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_transform(struct wlr_scene_buffer *scene_buffer,
		enum wl_output_transform transform) {
	if (scene_buffer->transform == transform) {
		return;
	}

	scene_buffer->transform = transform;

	scene_node_invalidate_layout(&scene_buffer->node);
	scene_node_invalidate_bounding_box(&scene_buffer->node);
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_send_frame_done(struct wlr_scene_buffer *scene_buffer,
		struct wlr_scene_frame_done_event *event) {
	if (!pixman_region32_empty(&scene_buffer->node.visible)) {
		wl_signal_emit_mutable(&scene_buffer->events.frame_done, event);
	}
}

void wlr_scene_buffer_set_opacity(struct wlr_scene_buffer *scene_buffer,
		float opacity) {
	if (scene_buffer->opacity == opacity) {
		return;
	}

	assert(opacity >= 0 && opacity <= 1);
	scene_buffer->opacity = opacity;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_filter_mode(struct wlr_scene_buffer *scene_buffer,
		enum wlr_scale_filter_mode filter_mode) {
	if (scene_buffer->filter_mode == filter_mode) {
		return;
	}

	scene_buffer->filter_mode = filter_mode;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_transfer_function(struct wlr_scene_buffer *scene_buffer,
		enum wlr_color_transfer_function transfer_function) {
	if (scene_buffer->transfer_function == transfer_function) {
		return;
	}

	scene_buffer->transfer_function = transfer_function;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_primaries(struct wlr_scene_buffer *scene_buffer,
		enum wlr_color_named_primaries primaries) {
	if (scene_buffer->primaries == primaries) {
		return;
	}

	scene_buffer->primaries = primaries;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_color_encoding(struct wlr_scene_buffer *scene_buffer,
		enum wlr_color_encoding color_encoding) {
	if (scene_buffer->color_encoding == color_encoding) {
		return;
	}

	scene_buffer->color_encoding = color_encoding;
	scene_node_update(&scene_buffer->node, NULL);
}

void wlr_scene_buffer_set_color_range(struct wlr_scene_buffer *scene_buffer,
		enum wlr_color_range color_range) {
	if (scene_buffer->color_range == color_range) {
		return;
	}

	scene_buffer->color_range = color_range;
	scene_node_update(&scene_buffer->node, NULL);
}

static struct wlr_texture *scene_buffer_get_texture(
		struct wlr_scene_buffer *scene_buffer, struct wlr_renderer *renderer) {
	if (scene_buffer->buffer == NULL || scene_buffer->texture != NULL) {
		return scene_buffer->texture;
	}

	struct wlr_client_buffer *client_buffer =
		wlr_client_buffer_get(scene_buffer->buffer);
	if (client_buffer != NULL) {
		return client_buffer->texture;
	}

	struct wlr_texture *texture =
		wlr_texture_from_buffer(renderer, scene_buffer->buffer);
	if (texture != NULL && scene_buffer->own_buffer) {
		scene_buffer->own_buffer = false;
		wlr_buffer_unlock(scene_buffer->buffer);
	}
	scene_buffer_set_texture(scene_buffer, texture);
	return texture;
}

void wlr_scene_node_set_enabled(struct wlr_scene_node *node, bool enabled) {
	if (node->enabled == enabled) {
		return;
	}

	int x, y;
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	if (wlr_scene_node_coords(node, &x, &y)) {
		scene_node_visibility(node, &visible);
	}

	node->enabled = enabled;

	scene_node_invalidate_layout(node);
	scene_node_invalidate_bounding_box(node);
	scene_node_update(node, &visible);
}

void wlr_scene_node_set_position(struct wlr_scene_node *node, int x, int y) {
	if (node->x == x && node->y == y) {
		return;
	}

	node->x = x;
	node->y = y;

	scene_node_invalidate_layout(node);
	scene_node_invalidate_bounding_box(node);
	scene_node_update(node, NULL);
}

void wlr_scene_node_place_above(struct wlr_scene_node *node,
		struct wlr_scene_node *sibling) {
	assert(node != sibling);
	assert(node->parent == sibling->parent);

	if (node->link.prev == &sibling->link) {
		return;
	}

	wl_list_remove(&node->link);
	wl_list_insert(&sibling->link, &node->link);
	scene_node_update(node, NULL);
}

void wlr_scene_node_place_below(struct wlr_scene_node *node,
		struct wlr_scene_node *sibling) {
	assert(node != sibling);
	assert(node->parent == sibling->parent);

	if (node->link.next == &sibling->link) {
		return;
	}

	wl_list_remove(&node->link);
	wl_list_insert(sibling->link.prev, &node->link);
	scene_node_update(node, NULL);
}

void wlr_scene_node_raise_to_top(struct wlr_scene_node *node) {
	struct wlr_scene_node *current_top = wl_container_of(
		node->parent->children.prev, current_top, link);
	if (node == current_top) {
		return;
	}
	wlr_scene_node_place_above(node, current_top);
}

void wlr_scene_node_lower_to_bottom(struct wlr_scene_node *node) {
	struct wlr_scene_node *current_bottom = wl_container_of(
		node->parent->children.next, current_bottom, link);
	if (node == current_bottom) {
		return;
	}
	wlr_scene_node_place_below(node, current_bottom);
}

void wlr_scene_node_reparent(struct wlr_scene_node *node,
		struct wlr_scene_tree *new_parent) {
	assert(new_parent != NULL);

	if (node->parent == new_parent) {
		return;
	}

	/* Ensure that a node cannot become its own ancestor */
	for (struct wlr_scene_tree *ancestor = new_parent; ancestor != NULL;
			ancestor = ancestor->node.parent) {
		assert(&ancestor->node != node);
	}

	int x, y;
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	if (wlr_scene_node_coords(node, &x, &y)) {
		scene_node_visibility(node, &visible);
	}

	scene_node_invalidate_layout(node);
	scene_node_invalidate_bounding_box(node);

	wl_list_remove(&node->link);
	node->parent = new_parent;
	wl_list_insert(new_parent->children.prev, &node->link);

	scene_node_invalidate_layout(node);
	scene_node_invalidate_bounding_box(node);
	scene_node_update(node, &visible);
}

bool wlr_scene_node_coords(struct wlr_scene_node *node,
		int *lx_ptr, int *ly_ptr) {
	double lx, ly;
	bool result = scene_node_coords(node, &lx, &ly);
	*lx_ptr = round(lx);
	*ly_ptr = round(ly);
	return result;
}

void wlr_scene_node_for_each_buffer(struct wlr_scene_node *node,
		wlr_scene_buffer_iterator_func_t user_iterator, void *user_data) {
	if (!node->enabled) {
		return;
	}

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
		int lx, ly;
		wlr_scene_node_coords(node, &lx, &ly);
		user_iterator(scene_buffer, lx, ly, user_data);
	} else if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			wlr_scene_node_for_each_buffer(child, user_iterator, user_data);
		}
	}
}

struct node_at_data {
	double lx, ly;
	double rx, ry;
	struct wlr_scene_node *node;
};

static bool scene_node_at_iterator(struct wlr_scene_node *node, void *data) {
	struct node_at_data *at_data = data;

	struct wlr_box extents;
	scene_node_get_extents(node, &extents);

	double h_scale, v_scale;
	scene_node_get_scale(node, &h_scale, &v_scale);

	double rx = (at_data->lx - extents.x) / h_scale;
	double ry = (at_data->ly - extents.y) / v_scale;

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		if (scene_buffer->point_accepts_input &&
				!scene_buffer->point_accepts_input(scene_buffer, &rx, &ry)) {
			return false;
		}
	}

	at_data->rx = rx;
	at_data->ry = ry;
	at_data->node = node;
	return true;
}

struct wlr_scene_node *wlr_scene_node_at(struct wlr_scene_node *node,
		double lx, double ly, double *nx, double *ny) {
	struct wlr_box box = {
		.x = floor(lx),
		.y = floor(ly),
		.width = 1,
		.height = 1
	};

	struct node_at_data data = {
		.lx = lx,
		.ly = ly
	};

	if (scene_nodes_in_box(node, &box, scene_node_at_iterator, &data)) {
		if (nx) {
			*nx = data.rx;
		}
		if (ny) {
			*ny = data.ry;
		}
		return data.node;
	}

	return NULL;
}

static float get_luminance_multiplier(const struct wlr_color_luminances *src_lum,
		const struct wlr_color_luminances *dst_lum) {
	return (dst_lum->reference / src_lum->reference) * (src_lum->max / dst_lum->max);
}

static void scene_entry_render(struct render_list_entry *entry, const struct render_data *data) {
	struct wlr_scene_node *node = entry->node;

	float transform_opacity = scene_node_transform_opacity(node);
	if (transform_opacity <= 0.0f) {
		return;
	}

	pixman_region32_t render_region;
	pixman_region32_init(&render_region);
	pixman_region32_copy(&render_region, &node->visible);
	pixman_region32_translate(&render_region, -data->logical.x, -data->logical.y);
	logical_to_buffer_coords(&render_region, data, true);
	pixman_region32_intersect(&render_region, &render_region, &data->damage);
	if (pixman_region32_empty(&render_region)) {
		pixman_region32_fini(&render_region);
		return;
	}

	struct wlr_box dst_box;
	scene_node_get_extents(node, &dst_box);
	dst_box.x -= data->logical.x;
	dst_box.y -= data->logical.y;

	transform_output_box(&dst_box, data);

	pixman_region32_t opaque;
	pixman_region32_init(&opaque);
	scene_node_opaque_region(node, &opaque);
	logical_to_buffer_coords(&opaque, data, false);
	pixman_region32_subtract(&opaque, &render_region, &opaque);

	switch (node->type) {
	case WLR_SCENE_NODE_TREE:
	case WLR_SCENE_NODE_TRANSFORM:
		assert(false);
		break;
	case WLR_SCENE_NODE_RECT:;
		struct wlr_scene_rect *scene_rect = wlr_scene_rect_from_node(node);

		if (transform_opacity >= 0.99f && scene_rect->backdrop_blur &&
				data->output->scene->blur.passes > 0 && data->output->scene->blur.strength > 0.0f) {
			pixman_region32_t clip;
			pixman_region32_init(&clip);
			pixman_region32_intersect_rect(&clip, &render_region,
				dst_box.x, dst_box.y, dst_box.width, dst_box.height);
			if (!pixman_region32_empty(&clip)) {
				scene_render_blur(data->output->scene, NULL, NULL,
					NULL, &dst_box, data, &clip, true, false);
			}
			pixman_region32_fini(&clip);
		}

		wlr_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
			.box = dst_box,
			.color = {
				.r = scene_rect->color[0] * transform_opacity,
				.g = scene_rect->color[1] * transform_opacity,
				.b = scene_rect->color[2] * transform_opacity,
				.a = scene_rect->color[3] * transform_opacity,
			},
			.clip = &render_region,
		});
		break;
	case WLR_SCENE_NODE_BUFFER:;
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
		float opacity = scene_buffer->opacity * transform_opacity;
		/* [force-transparency] compositor force transparency for toplevel windows & SSD titlebars */
		struct wlr_scene_surface *rain_surf = wlr_scene_surface_try_from_buffer(scene_buffer);
		bool force_trans = rain_surf != NULL &&
			scene_surface_is_force_transparent(data->output->scene, rain_surf, data, &dst_box);
		bool force_ssd = rain_surf == NULL &&
			scene_buffer_is_force_transparent_ssd(data->output->scene, scene_buffer, data, &dst_box);
		if (force_trans || force_ssd) {
			opacity *= data->output->scene->blur.force_opacity;
		}

		if (scene_buffer->is_single_pixel_buffer) {
			/* [force-transparency] backdrop blur behind forced-transparent single-pixel surfaces */
			if (force_trans && transform_opacity >= 0.99f && scene_has_backdrop_effect(data->output->scene)) {
				pixman_region32_t spb_clip;
				pixman_region32_init(&spb_clip);
				pixman_region32_intersect_rect(&spb_clip, &render_region,
					dst_box.x, dst_box.y, dst_box.width, dst_box.height);
				if (!pixman_region32_empty(&spb_clip)) {
					scene_render_blur(data->output->scene, NULL, NULL,
						NULL, &dst_box, data, &spb_clip, true, true);
				}
				pixman_region32_fini(&spb_clip);
			}
			float spb_scale = force_trans ? (transform_opacity * data->output->scene->blur.force_opacity) : transform_opacity;
			// Render the buffer as a rect, this is likely to be more efficient
			wlr_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
				.box = dst_box,
				.color = {
					.r = (float)scene_buffer->single_pixel_buffer_color[0] /
						(float)UINT32_MAX * spb_scale,
					.g = (float)scene_buffer->single_pixel_buffer_color[1] /
						(float)UINT32_MAX * spb_scale,
					.b = (float)scene_buffer->single_pixel_buffer_color[2] /
						(float)UINT32_MAX * spb_scale,
					.a = (float)scene_buffer->single_pixel_buffer_color[3] /
						(float)UINT32_MAX * opacity,
				},
				.clip = &render_region,
			});
			break;
		}

		struct wlr_texture *texture = scene_buffer_get_texture(scene_buffer,
			data->output->output->renderer);
		if (texture == NULL) {
			scene_output_damage(data->output, &render_region);
			break;
		}

		struct wlr_scene_surface *scene_surface =
			wlr_scene_surface_try_from_buffer(scene_buffer);
		if (transform_opacity >= 0.99f) {
			if (scene_surface != NULL) {
				pixman_region32_t blur_region;
				pixman_region32_init(&blur_region);
				if (scene_surface_blur_region(data->output->scene, scene_surface,
						data, &dst_box, &blur_region)) {
					pixman_box32_t *fe = pixman_region32_extents(&blur_region);
					struct wlr_box glass_box = {
						.x = fe->x1,
						.y = fe->y1,
						.width = fe->x2 - fe->x1,
						.height = fe->y2 - fe->y1,
					};
					pixman_region32_intersect(&blur_region, &blur_region,
						&render_region);
					if (!pixman_region32_empty(&blur_region)) {
						struct wlr_surface *br_root = wlr_surface_get_root_surface(scene_surface->surface);
						if (!force_trans || !scene_rain_root_already_blurred(data->output->scene, br_root)) {
							/* [tahoe-glass] expand integer wl_region scissor by 2px (clamped
							 * to glass_box) so glScissor never bites notches out of the
							 * shader's analytic SDF anti-aliased rounded corners. */
							pixman_region32_t scissor_region;
							pixman_region32_init(&scissor_region);
							if (data->output->scene->blur.corner_radius > 0.5f &&
									(data->output->scene->blur.clear_glass ||
									data->output->scene->blur.rim_dynamic > 0.001f)) {
								pixman_region32_copy(&scissor_region, &blur_region);
								wlr_region_expand(&scissor_region, &scissor_region, 2);
								pixman_region32_intersect_rect(&scissor_region,
									&scissor_region, glass_box.x, glass_box.y,
									glass_box.width, glass_box.height);
								pixman_region32_intersect(&scissor_region,
									&scissor_region, &render_region);
							} else {
								pixman_region32_copy(&scissor_region, &blur_region);
							}
							scene_surface_render_blur(data->output->scene,
								scene_surface, texture, &glass_box, data, &scissor_region, force_trans);
							pixman_region32_fini(&scissor_region);
						}
					}
				}
				pixman_region32_fini(&blur_region);
			} else if (scene_buffer->backdrop_blur && scene_has_backdrop_effect(data->output->scene)) {
				pixman_region32_t clip;
				pixman_region32_init(&clip);
				pixman_region32_intersect_rect(&clip, &render_region,
					dst_box.x, dst_box.y, dst_box.width, dst_box.height);
				if (!pixman_region32_empty(&clip)) {
					struct wlr_fbox src = scene_buffer->src_box;
					if (wlr_fbox_empty(&src)) {
						src = (struct wlr_fbox){
							.width = texture->width,
							.height = texture->height,
						};
					}
					src.x /= texture->width;
					src.y /= texture->height;
					src.width /= texture->width;
					src.height /= texture->height;
					scene_render_blur(data->output->scene, texture, &dst_box,
						&src, &dst_box, data, &clip, false, force_ssd);
				}
				pixman_region32_fini(&clip);
			}
		}

		enum wl_output_transform transform =
			wlr_output_transform_invert(scene_buffer->transform);
		transform = wlr_output_transform_compose(transform, data->transform);

		struct wlr_color_primaries primaries = {0};
		if (scene_buffer->primaries != 0) {
			wlr_color_primaries_from_named(&primaries, scene_buffer->primaries);
		}

		struct wlr_color_luminances src_lum, srgb_lum;
		wlr_color_transfer_function_get_default_luminance(
			scene_buffer->transfer_function, &src_lum);
		wlr_color_transfer_function_get_default_luminance(
			WLR_COLOR_TRANSFER_FUNCTION_SRGB, &srgb_lum);
		float luminance_multiplier = get_luminance_multiplier(&src_lum, &srgb_lum);

		/* [paper-mode] apply torn-paper shader to floating XDG/XWayland toplevels & child subsurfaces */
		bool paper_on = false;
		float paper_seed = 17.3f;
		float paper_geom[4] = { 0.0f, 0.0f, (float)dst_box.width, (float)dst_box.height };
		if (data->output->scene->paper.enabled &&
				scene_buffer->paper_ssd_titlebar &&
				dst_box.width >= 120 && dst_box.height >= 12) {
			/* Tear top, left, and right edges of SSD titlebar; keep bottom straight */
			paper_on = true;
			paper_seed = (float)(((uintptr_t)scene_buffer >> 4) % 997) * 0.37f + 11.7f;
			paper_geom[0] = 0.0f;
			paper_geom[1] = 0.0f;
			paper_geom[2] = (float)dst_box.width;
			paper_geom[3] = (float)dst_box.height + 40.0f;
		} else if (data->output->scene->paper.enabled &&
				dst_box.width >= 64 && dst_box.height >= 48) {
			struct wlr_scene_surface *paper_surf = wlr_scene_surface_try_from_buffer(scene_buffer);
			if (paper_surf && paper_surf->surface) {
				struct wlr_surface *root_surf = wlr_surface_get_root_surface(paper_surf->surface);
				struct wlr_xdg_toplevel *tl = root_surf ? wlr_xdg_toplevel_try_from_wlr_surface(root_surf) : NULL;
				if (tl && !tl->current.fullscreen) {
					int sub_x = 0, sub_y = 0;
					struct wlr_surface *cur = paper_surf->surface;
					while (cur && cur != root_surf) {
						struct wlr_subsurface *sub = wlr_subsurface_try_from_wlr_surface(cur);
						if (!sub) break;
						sub_x += sub->current.x;
						sub_y += sub->current.y;
						cur = sub->parent;
					}
					float sx = (paper_surf->surface->current.width > 0)
						? ((float)dst_box.width / (float)paper_surf->surface->current.width)
						: data->output->output->scale;
					float sy = (paper_surf->surface->current.height > 0)
						? ((float)dst_box.height / (float)paper_surf->surface->current.height)
						: data->output->output->scale;
					struct wlr_box geo = tl->base->geometry;
					int gw_l = geo.width > 0 ? geo.width : root_surf->current.width;
					int gh_l = geo.height > 0 ? geo.height : root_surf->current.height;
					if (gw_l >= 160 && gh_l >= 120) {
						paper_on = true;
						paper_seed = (float)(((uintptr_t)root_surf >> 4) % 997) * 0.37f + 3.1f;
						paper_geom[0] = (float)(geo.x - sub_x) * sx;
						paper_geom[1] = (float)(geo.y - sub_y) * sy;
						paper_geom[2] = (float)gw_l * sx;
						paper_geom[3] = (float)gh_l * sy;
					}
				} else if (!tl && root_surf && root_surf->role &&
						root_surf->role->name &&
						strcmp(root_surf->role->name, "xwayland_surface") == 0 &&
						(dst_box.width < data->output->output->width - 12 ||
						 dst_box.height < data->output->output->height - 48)) {
					paper_on = true;
					paper_seed = (float)(((uintptr_t)root_surf >> 4) % 997) * 0.37f + 3.1f;
				}
			}
		}
		/* [snow-glass-tex] snow cap & corner frost on toplevel windows & SSD titlebars */
		bool snow_win_on = false;
		float snow_win_seed = 9.7f;
		float snow_win_geom[4] = { 0.0f, 0.0f, (float)dst_box.width, (float)dst_box.height };
		if (data->output->scene->snow.enabled &&
				(data->output->scene->snow.snow_cap || data->output->scene->snow.frost_strength > 0.001f)) {
			if (scene_buffer->paper_ssd_titlebar && dst_box.width >= 120 && dst_box.height >= 12) {
				snow_win_on = true;
				snow_win_seed = (float)(((uintptr_t)scene_buffer >> 4) % 997) * 0.31f + 5.3f;
				snow_win_geom[0] = 0.0f;
				snow_win_geom[1] = 0.0f;
				snow_win_geom[2] = (float)dst_box.width;
				snow_win_geom[3] = (float)dst_box.height + 64.0f;
			} else if (rain_surf && rain_surf->surface && dst_box.width >= 64 && dst_box.height >= 48) {
				struct wlr_surface *root_surf = wlr_surface_get_root_surface(rain_surf->surface);
				struct wlr_xdg_toplevel *tl = root_surf ? wlr_xdg_toplevel_try_from_wlr_surface(root_surf) : NULL;
				if (tl && !tl->current.fullscreen) {
					int sub_x = 0, sub_y = 0;
					struct wlr_surface *cur = rain_surf->surface;
					while (cur && cur != root_surf) {
						struct wlr_subsurface *sub = wlr_subsurface_try_from_wlr_surface(cur);
						if (!sub) break;
						sub_x += sub->current.x;
						sub_y += sub->current.y;
						cur = sub->parent;
					}
					float sx = (rain_surf->surface->current.width > 0)
						? ((float)dst_box.width / (float)rain_surf->surface->current.width)
						: data->output->output->scale;
					float sy = (rain_surf->surface->current.height > 0)
						? ((float)dst_box.height / (float)rain_surf->surface->current.height)
						: data->output->output->scale;
					struct wlr_box geo = tl->base->geometry;
					int gw_l = geo.width > 0 ? geo.width : root_surf->current.width;
					int gh_l = geo.height > 0 ? geo.height : root_surf->current.height;
					if (gw_l >= 140 && gh_l >= 100) {
						snow_win_on = true;
						snow_win_seed = (float)(((uintptr_t)root_surf >> 4) % 997) * 0.31f + 2.7f;
						snow_win_geom[0] = (float)(geo.x - sub_x) * sx;
						snow_win_geom[1] = (float)(geo.y - sub_y) * sy;
						snow_win_geom[2] = (float)gw_l * sx;
						snow_win_geom[3] = (float)gh_l * sy;
					}
				} else if (!tl && root_surf && root_surf->role &&
						root_surf->role->name &&
						strcmp(root_surf->role->name, "xwayland_surface") == 0 &&
						(dst_box.width < data->output->output->width - 2 ||
						 dst_box.height < data->output->output->height - 2)) {
					snow_win_on = true;
					snow_win_seed = (float)(((uintptr_t)root_surf >> 4) % 997) * 0.31f + 2.7f;
				}
			}
		}
		bool round_bottom_on = false;
		float round_bottom_geom[4] = { 0.0f, 0.0f, (float)dst_box.width, (float)dst_box.height };
		float round_bottom_top_radius = 0.0f;
		float round_bottom_radius = 0.0f;
		struct wlr_scene_tree *round_tree = find_bottom_corner_tree(node);
		if (round_tree != NULL) {
			int rx = 0, ry = 0, tx = 0, ty = 0;
			wlr_scene_node_coords(node, &rx, &ry);
			wlr_scene_node_coords(&round_tree->node, &tx, &ty);
			float rscale = data->output->output->scale;
			round_bottom_on = true;
			round_bottom_geom[0] = (float)(tx - rx) * rscale;
			round_bottom_geom[1] = (float)(ty - ry) * rscale;
			round_bottom_geom[2] = (float)round_tree->corner_width * rscale;
			round_bottom_geom[3] = (float)round_tree->corner_height * rscale;
			round_bottom_top_radius = (float)round_tree->corner_top_radius * rscale;
			round_bottom_radius = (float)round_tree->corner_bottom_radius * rscale;
		}
		wlr_render_pass_add_texture(data->render_pass, &(struct wlr_render_texture_options) {
			.texture = texture,
			.src_box = scene_buffer->src_box,
			.dst_box = dst_box,
			.transform = transform,
			.clip = &render_region,
			.alpha = &opacity,
			.filter_mode = scene_buffer->filter_mode,
			.blend_mode = !data->output->scene->calculate_visibility ||
					(round_bottom_on || paper_on || force_trans || force_ssd || !pixman_region32_empty(&opaque)) ?
				WLR_RENDER_BLEND_MODE_PREMULTIPLIED : WLR_RENDER_BLEND_MODE_NONE,
			.transfer_function = scene_buffer->transfer_function,
			.primaries = scene_buffer->primaries != 0 ? &primaries : NULL,
			.color_encoding = scene_buffer->color_encoding,
			.color_range = scene_buffer->color_range,
			.luminance_multiplier = &luminance_multiplier,
			.wait_timeline = scene_buffer->wait_timeline,
			.wait_point = scene_buffer->wait_point,
			.paper_enabled = paper_on,
			.paper_geom = { paper_geom[0], paper_geom[1], paper_geom[2], paper_geom[3] },
			.paper_seed = paper_seed,
			.paper_roughness = data->output->scene->paper.roughness,
			.paper_grain = data->output->scene->paper.grain,
			.paper_tape = data->output->scene->paper.tape,
			.round_bottom_enabled = round_bottom_on,
			.round_bottom_geom = {
				round_bottom_geom[0], round_bottom_geom[1],
				round_bottom_geom[2], round_bottom_geom[3],
			},
			.round_bottom_top_radius = round_bottom_top_radius,
			.round_bottom_radius = round_bottom_radius,
			/* [rain-glass-bg] outdoor falling rain on wallpaper background layer */
			.rain_bg_enabled = data->output->scene->rain.outdoor_rain &&
				rain_surf != NULL && rain_surf->surface != NULL &&
				dst_box.width >= 320 && dst_box.height >= 200 &&
				({ struct wlr_layer_surface_v1 *_ls = wlr_layer_surface_v1_try_from_wlr_surface(
					wlr_surface_get_root_surface(rain_surf->surface));
					_ls != NULL && _ls->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND; }),
			.rain_bg_time = data->output->scene->rain.time,
			.rain_bg_intensity = data->output->scene->rain.intensity,
			.rain_bg_speed = data->output->scene->rain.drop_speed,
			.rain_bg_wind = tanf(data->output->scene->rain.wind_angle * 0.0174532925f),
			/* [snow-glass-tex] outdoor falling snow on wallpaper + window snow cap & corner frost */
			.snow_bg_enabled = data->output->scene->snow.outdoor_snow &&
				rain_surf != NULL && rain_surf->surface != NULL &&
				dst_box.width >= 320 && dst_box.height >= 200 &&
				({ struct wlr_layer_surface_v1 *_ls = wlr_layer_surface_v1_try_from_wlr_surface(
					wlr_surface_get_root_surface(rain_surf->surface));
					_ls != NULL && _ls->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND; }),
			.snow_bg_time = data->output->scene->snow.time,
			.snow_bg_intensity = data->output->scene->snow.intensity,
			.snow_bg_speed = data->output->scene->snow.fall_speed,
			.snow_bg_size_px = data->output->scene->snow.flake_size * data->scale,
			.snow_bg_wind = tanf(data->output->scene->snow.wind_angle * 0.0174532925f),
			.snow_win_enabled = snow_win_on,
			.snow_win_geom = { snow_win_geom[0], snow_win_geom[1], snow_win_geom[2], snow_win_geom[3] },
			.snow_win_seed = snow_win_seed,
			.snow_win_frost = data->output->scene->snow.frost_strength,
			.snow_win_cap = data->output->scene->snow.snow_cap,
			.snow_win_cap_h = data->output->scene->snow.snow_cap_height * data->scale,
		});

		struct wlr_scene_output_sample_event sample_event = {
			.output = data->output,
			.direct_scanout = false,
			.release_timeline = data->output->in_timeline,
			.release_point = data->output->in_point,
		};
		wl_signal_emit_mutable(&scene_buffer->events.output_sample, &sample_event);

		if (entry->highlight_transparent_region) {
			wlr_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
				.box = dst_box,
				.color = { .r = 0, .g = 0.3, .b = 0, .a = 0.3 },
				.clip = &opaque,
			});
		}

		break;
	}

	pixman_region32_fini(&opaque);
	pixman_region32_fini(&render_region);
}

static void scene_handle_linux_dmabuf_v1_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_scene *scene =
		wl_container_of(listener, scene, linux_dmabuf_v1_destroy);
	wl_list_remove(&scene->linux_dmabuf_v1_destroy.link);
	wl_list_init(&scene->linux_dmabuf_v1_destroy.link);
	scene->linux_dmabuf_v1 = NULL;
}

void wlr_scene_set_linux_dmabuf_v1(struct wlr_scene *scene,
		struct wlr_linux_dmabuf_v1 *linux_dmabuf_v1) {
	assert(scene->linux_dmabuf_v1 == NULL);
	scene->linux_dmabuf_v1 = linux_dmabuf_v1;
	scene->linux_dmabuf_v1_destroy.notify = scene_handle_linux_dmabuf_v1_destroy;
	wl_signal_add(&linux_dmabuf_v1->events.destroy, &scene->linux_dmabuf_v1_destroy);
}

static void scene_handle_gamma_control_manager_v1_set_gamma(struct wl_listener *listener,
		void *data) {
	const struct wlr_gamma_control_manager_v1_set_gamma_event *event = data;
	struct wlr_scene *scene =
		wl_container_of(listener, scene, gamma_control_manager_v1_set_gamma);
	struct wlr_scene_output *output = wlr_scene_get_scene_output(scene, event->output);
	if (!output) {
		// this scene might not own this output.
		return;
	}

	output->gamma_lut_changed = true;
	output->gamma_lut = event->control;
	wlr_color_transform_unref(output->gamma_lut_color_transform);
	output->gamma_lut_color_transform = wlr_gamma_control_v1_get_color_transform(event->control);
	wlr_output_schedule_frame(output->output);
}

static void scene_handle_gamma_control_manager_v1_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_scene *scene =
		wl_container_of(listener, scene, gamma_control_manager_v1_destroy);
	wl_list_remove(&scene->gamma_control_manager_v1_destroy.link);
	wl_list_init(&scene->gamma_control_manager_v1_destroy.link);
	wl_list_remove(&scene->gamma_control_manager_v1_set_gamma.link);
	wl_list_init(&scene->gamma_control_manager_v1_set_gamma.link);
	scene->gamma_control_manager_v1 = NULL;

	struct wlr_scene_output *output;
	wl_list_for_each(output, &scene->outputs, link) {
		output->gamma_lut_changed = false;
		output->gamma_lut = NULL;
		wlr_color_transform_unref(output->gamma_lut_color_transform);
		output->gamma_lut_color_transform = NULL;
	}
}

void wlr_scene_set_gamma_control_manager_v1(struct wlr_scene *scene,
	    struct wlr_gamma_control_manager_v1 *gamma_control) {
	assert(scene->gamma_control_manager_v1 == NULL);
	scene->gamma_control_manager_v1 = gamma_control;

	scene->gamma_control_manager_v1_destroy.notify =
		scene_handle_gamma_control_manager_v1_destroy;
	wl_signal_add(&gamma_control->events.destroy, &scene->gamma_control_manager_v1_destroy);
	scene->gamma_control_manager_v1_set_gamma.notify =
		scene_handle_gamma_control_manager_v1_set_gamma;
	wl_signal_add(&gamma_control->events.set_gamma, &scene->gamma_control_manager_v1_set_gamma);
}

static void scene_handle_color_manager_v1_destroy(struct wl_listener *listener, void *data) {
	struct wlr_scene *scene = wl_container_of(listener, scene, color_manager_v1_destroy);
	wl_list_remove(&scene->color_manager_v1_destroy.link);
	wl_list_init(&scene->color_manager_v1_destroy.link);
	scene->color_manager_v1 = NULL;
}

void wlr_scene_set_color_manager_v1(struct wlr_scene *scene, struct wlr_color_manager_v1 *manager) {
	assert(scene->color_manager_v1 == NULL);
	scene->color_manager_v1 = manager;

	scene->color_manager_v1_destroy.notify = scene_handle_color_manager_v1_destroy;
	wl_signal_add(&manager->events.destroy, &scene->color_manager_v1_destroy);
}

static void scene_output_handle_destroy(struct wlr_addon *addon) {
	struct wlr_scene_output *scene_output =
		wl_container_of(addon, scene_output, addon);
	wlr_scene_output_destroy(scene_output);
}

static const struct wlr_addon_interface output_addon_impl = {
	.name = "wlr_scene_output",
	.destroy = scene_output_handle_destroy,
};

static void scene_node_output_update(struct wlr_scene_node *node,
		struct wl_list *outputs, struct wlr_scene_output *ignore,
		struct wlr_scene_output *force) {
	if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_output_update(child, outputs, ignore, force);
		}
		return;
	}

	update_node_update_outputs(node, outputs, ignore, force);
}

static void scene_output_update_geometry(struct wlr_scene_output *scene_output,
		bool force_update) {
	scene_output_damage_whole(scene_output);

	scene_node_output_update(&scene_output->scene->tree.node,
			&scene_output->scene->outputs, NULL, force_update ? scene_output : NULL);
}

static void scene_output_handle_commit(struct wl_listener *listener, void *data) {
	struct wlr_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_commit);
	struct wlr_output_event_commit *event = data;
	const struct wlr_output_state *state = event->state;

	// if the output has been committed with a certain damage, we know that region
	// will be acknowledged by the backend so we don't need to keep track of it
	// anymore
	if (state->committed & WLR_OUTPUT_STATE_BUFFER) {
		if (state->committed & WLR_OUTPUT_STATE_DAMAGE) {
			pixman_region32_subtract(&scene_output->pending_commit_damage,
				&scene_output->pending_commit_damage, &state->damage);
		} else {
			pixman_region32_fini(&scene_output->pending_commit_damage);
			pixman_region32_init(&scene_output->pending_commit_damage);
		}
	}

	bool force_update = state->committed & (
		WLR_OUTPUT_STATE_TRANSFORM |
		WLR_OUTPUT_STATE_SCALE |
		WLR_OUTPUT_STATE_SUBPIXEL);

	if (force_update || state->committed & (WLR_OUTPUT_STATE_MODE |
			WLR_OUTPUT_STATE_ENABLED)) {
		scene_output_update_geometry(scene_output, force_update);
	}

	if (scene_output->scene->debug_damage_option == WLR_SCENE_DEBUG_DAMAGE_HIGHLIGHT &&
			!wl_list_empty(&scene_output->damage_highlight_regions)) {
		wlr_output_schedule_frame(scene_output->output);
	}

	// Next time the output is enabled, try to re-apply the gamma LUT
	if (scene_output->scene->gamma_control_manager_v1 &&
			(state->committed & WLR_OUTPUT_STATE_ENABLED) &&
			!scene_output->output->enabled) {
		scene_output->gamma_lut_changed = true;
	}
}

static void scene_output_handle_damage(struct wl_listener *listener, void *data) {
	struct wlr_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_damage);
	struct wlr_output *output = scene_output->output;
	struct wlr_output_event_damage *event = data;

	int width, height;
	wlr_output_transformed_resolution(output, &width, &height);

	pixman_region32_t damage;
	pixman_region32_init(&damage);
	pixman_region32_copy(&damage, event->damage);
	wlr_region_transform(&damage, &damage,
		wlr_output_transform_invert(output->transform), width, height);
	scene_output_damage(scene_output, &damage);
	pixman_region32_fini(&damage);
}

static void scene_output_handle_needs_frame(struct wl_listener *listener, void *data) {
	struct wlr_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_needs_frame);
	wlr_output_schedule_frame(scene_output->output);
}

struct wlr_scene_output *wlr_scene_output_create(struct wlr_scene *scene,
		struct wlr_output *output) {
	struct wlr_scene_output *scene_output = calloc(1, sizeof(*scene_output));
	if (scene_output == NULL) {
		return NULL;
	}

	scene_output->output = output;
	scene_output->scene = scene;
	wlr_addon_init(&scene_output->addon, &output->addons, scene, &output_addon_impl);

	wlr_damage_ring_init(&scene_output->damage_ring);
	pixman_region32_init(&scene_output->pending_commit_damage);
	wl_list_init(&scene_output->damage_highlight_regions);

	int prev_output_index = -1;
	struct wl_list *prev_output_link = &scene->outputs;

	struct wlr_scene_output *current_output;
	wl_list_for_each(current_output, &scene->outputs, link) {
		if (prev_output_index + 1 != current_output->index) {
			break;
		}

		prev_output_index = current_output->index;
		prev_output_link = &current_output->link;
	}

	int drm_fd = wlr_backend_get_drm_fd(output->backend);
	if (drm_fd >= 0 && output->backend->features.timeline &&
			output->renderer != NULL && output->renderer->features.timeline) {
		scene_output->in_timeline = wlr_drm_syncobj_timeline_create(drm_fd);
		scene_output->out_timeline = wlr_drm_syncobj_timeline_create(drm_fd);
		if (scene_output->in_timeline == NULL || scene_output->out_timeline == NULL) {
			wlr_drm_syncobj_timeline_unref(scene_output->in_timeline);
			wlr_drm_syncobj_timeline_unref(scene_output->out_timeline);
			return NULL;
		}
	}

	scene_output->index = prev_output_index + 1;
	assert(scene_output->index < 64);
	wl_list_insert(prev_output_link, &scene_output->link);

	wl_signal_init(&scene_output->events.destroy);

	scene_output->output_commit.notify = scene_output_handle_commit;
	wl_signal_add(&output->events.commit, &scene_output->output_commit);

	scene_output->output_damage.notify = scene_output_handle_damage;
	wl_signal_add(&output->events.damage, &scene_output->output_damage);

	scene_output->output_needs_frame.notify = scene_output_handle_needs_frame;
	wl_signal_add(&output->events.needs_frame, &scene_output->output_needs_frame);

	scene_output_update_geometry(scene_output, false);

	return scene_output;
}

static void highlight_region_destroy(struct highlight_region *damage) {
	wl_list_remove(&damage->link);
	pixman_region32_fini(&damage->region);
	free(damage);
}

void wlr_scene_output_destroy(struct wlr_scene_output *scene_output) {
	if (scene_output == NULL) {
		return;
	}

	wl_signal_emit_mutable(&scene_output->events.destroy, NULL);

	scene_node_output_update(&scene_output->scene->tree.node,
		&scene_output->scene->outputs, scene_output, NULL);

	assert(wl_list_empty(&scene_output->events.destroy.listener_list));

	struct highlight_region *damage, *tmp_damage;
	wl_list_for_each_safe(damage, tmp_damage, &scene_output->damage_highlight_regions, link) {
		highlight_region_destroy(damage);
	}

	wlr_addon_finish(&scene_output->addon);
	wlr_damage_ring_finish(&scene_output->damage_ring);
	pixman_region32_fini(&scene_output->pending_commit_damage);
	wl_list_remove(&scene_output->link);
	wl_list_remove(&scene_output->output_commit.link);
	wl_list_remove(&scene_output->output_damage.link);
	wl_list_remove(&scene_output->output_needs_frame.link);
	if (scene_output->in_timeline != NULL) {
		wlr_drm_syncobj_timeline_signal(scene_output->in_timeline, UINT64_MAX);
		wlr_drm_syncobj_timeline_unref(scene_output->in_timeline);
	}
	if (scene_output->out_timeline != NULL) {
		wlr_drm_syncobj_timeline_signal(scene_output->out_timeline, UINT64_MAX);
		wlr_drm_syncobj_timeline_unref(scene_output->out_timeline);
	}
	wlr_color_transform_unref(scene_output->gamma_lut_color_transform);
	wlr_color_transform_unref(scene_output->prev_gamma_lut_color_transform);
	wlr_color_transform_unref(scene_output->prev_supplied_color_transform);
	wlr_color_transform_unref(scene_output->combined_color_transform);
	wl_array_release(&scene_output->render_list);
	free(scene_output);
}

struct wlr_scene_output *wlr_scene_get_scene_output(struct wlr_scene *scene,
		struct wlr_output *output) {
	struct wlr_addon *addon =
		wlr_addon_find(&output->addons, scene, &output_addon_impl);
	if (addon == NULL) {
		return NULL;
	}
	struct wlr_scene_output *scene_output =
		wl_container_of(addon, scene_output, addon);
	return scene_output;
}

void wlr_scene_output_set_position(struct wlr_scene_output *scene_output,
		int lx, int ly) {
	if (scene_output->x == lx && scene_output->y == ly) {
		return;
	}

	scene_output->x = lx;
	scene_output->y = ly;

	scene_output_update_geometry(scene_output, false);
}

static bool scene_node_invisible(struct wlr_scene_node *node) {
	if (scene_node_is_tree(node)) {
		return true;
	} else if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *rect = wlr_scene_rect_from_node(node);

		return rect->color[3] == 0.f;
	} else if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);

		return buffer->buffer == NULL && buffer->texture == NULL;
	}

	return false;
}

struct render_list_constructor_data {
	struct wlr_box box;
	struct wl_array *render_list;
	bool calculate_visibility;
	bool highlight_transparent_region;
	bool fractional_scale;
};

static bool scene_buffer_is_black_opaque(struct wlr_scene_buffer *scene_buffer) {
	return scene_buffer->is_single_pixel_buffer &&
		scene_buffer->single_pixel_buffer_color[0] == 0 &&
		scene_buffer->single_pixel_buffer_color[1] == 0 &&
		scene_buffer->single_pixel_buffer_color[2] == 0 &&
		scene_buffer->single_pixel_buffer_color[3] == UINT32_MAX &&
		scene_buffer->opacity == 1.0;
}

static bool construct_render_list_iterator(struct wlr_scene_node *node,
		void *_data) {
	struct render_list_constructor_data *data = _data;

	if (scene_node_invisible(node)) {
		return false;
	}

	// While rendering, the background should always be black. If we see a
	// black rect, we can ignore rendering everything under the rect, and
	// unless fractional scale is used even the rect itself (to avoid running
	// into issues regarding damage region expansion).
	if (node->type == WLR_SCENE_NODE_RECT && data->calculate_visibility &&
			(!data->fractional_scale || data->render_list->size == 0)) {
		struct wlr_scene_rect *rect = wlr_scene_rect_from_node(node);
		float *black = (float[4]){ 0.f, 0.f, 0.f, 1.f };

		if (memcmp(rect->color, black, sizeof(float) * 4) == 0) {
			return false;
		}
	}

	// Apply the same special-case to black opaque single-pixel buffers
	if (node->type == WLR_SCENE_NODE_BUFFER && data->calculate_visibility &&
			(!data->fractional_scale || data->render_list->size == 0)) {
		struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);

		if (scene_buffer_is_black_opaque(scene_buffer)) {
			return false;
		}
	}

	pixman_region32_t intersection;
	pixman_region32_init(&intersection);
	pixman_region32_intersect_rect(&intersection, &node->visible,
			data->box.x, data->box.y,
			data->box.width, data->box.height);
	if (pixman_region32_empty(&intersection)) {
		pixman_region32_fini(&intersection);
		return false;
	}

	pixman_region32_fini(&intersection);

	struct render_list_entry *entry = wl_array_add(data->render_list, sizeof(*entry));
	if (!entry) {
		return false;
	}

	*entry = (struct render_list_entry){
		.node = node,
		.highlight_transparent_region = data->highlight_transparent_region,
	};

	return false;
}

static void scene_buffer_send_dmabuf_feedback(const struct wlr_scene *scene,
		struct wlr_scene_buffer *scene_buffer,
		const struct wlr_linux_dmabuf_feedback_v1_init_options *options) {
	if (!scene->linux_dmabuf_v1) {
		return;
	}

	struct wlr_scene_surface *surface = wlr_scene_surface_try_from_buffer(scene_buffer);
	if (!surface) {
		return;
	}

	// compare to the previous options so that we don't send
	// duplicate feedback events.
	if (memcmp(options, &scene_buffer->prev_feedback_options, sizeof(*options)) == 0) {
		return;
	}

	scene_buffer->prev_feedback_options = *options;

	struct wlr_linux_dmabuf_feedback_v1 feedback = {0};
	if (!wlr_linux_dmabuf_feedback_v1_init_with_options(&feedback, options)) {
		return;
	}

	enum wl_output_transform preferred_buffer_transform = WL_OUTPUT_TRANSFORM_NORMAL;
	if (options->scanout_primary_output != NULL) {
		preferred_buffer_transform = options->scanout_primary_output->transform;
	}

	// TODO: also send wl_surface.preferred_buffer_transform when running with
	// pure software rendering
	wlr_surface_set_preferred_buffer_transform(surface->surface, preferred_buffer_transform);
	wlr_linux_dmabuf_v1_set_surface_feedback(scene->linux_dmabuf_v1,
		surface->surface, &feedback);

	wlr_linux_dmabuf_feedback_v1_finish(&feedback);
}

static bool color_management_is_scanout_allowed(const struct wlr_output_image_description *img_desc,
		const struct wlr_scene_buffer *buffer) {
	// Disallow scanout if the output has colorimetry information but buffer
	// doesn't; allow it only if the output also lacks it.
	if (buffer->transfer_function == 0 && buffer->primaries == 0) {
		return img_desc == NULL;
	}

	// If the output has colorimetry information, the buffer must match it for
	// direct scanout to be allowed.
	if (img_desc != NULL) {
		return img_desc->transfer_function == buffer->transfer_function &&
				img_desc->primaries == buffer->primaries;
	}
	// If the output doesn't have colorimetry image description set, we can only
	// scan out buffers with default colorimetry (gamma2.2 transfer and sRGB
	// primaries) used in wlroots.
	return buffer->transfer_function == WLR_COLOR_TRANSFER_FUNCTION_GAMMA22 &&
			buffer->primaries == WLR_COLOR_NAMED_PRIMARIES_SRGB;
}

enum scene_direct_scanout_result {
	// This scene node is not a candidate for scanout
	SCANOUT_INELIGIBLE,

	// This scene node is a candidate for scanout, but is currently
	// incompatible due to e.g. buffer mismatch, and if possible we'd like to
	// resolve this incompatibility.
	SCANOUT_CANDIDATE,

	// Scanout is successful.
	SCANOUT_SUCCESS,
};

static enum scene_direct_scanout_result scene_entry_try_direct_scanout(
		struct render_list_entry *entry, struct wlr_output_state *state,
		const struct render_data *data) {
	struct wlr_scene_output *scene_output = data->output;
	struct wlr_scene_node *node = entry->node;

	if (!scene_output->scene->direct_scanout) {
		return SCANOUT_INELIGIBLE;
	}

	if (node->type != WLR_SCENE_NODE_BUFFER) {
		return SCANOUT_INELIGIBLE;
	}

	if (scene_node_transform_opacity(node) < 1.0f) {
		return SCANOUT_INELIGIBLE;
	}

	if (state->committed & (WLR_OUTPUT_STATE_MODE |
			WLR_OUTPUT_STATE_ENABLED |
			WLR_OUTPUT_STATE_RENDER_FORMAT)) {
		// Legacy DRM will explode if we try to modeset with a direct scanout buffer
		return SCANOUT_INELIGIBLE;
	}

	if (!wlr_output_is_direct_scanout_allowed(scene_output->output)) {
		return SCANOUT_INELIGIBLE;
	}

	struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
	if (buffer->buffer == NULL) {
		return SCANOUT_INELIGIBLE;
	}

	// The native size of the buffer after any transform is applied
	int default_width = buffer->buffer->width;
	int default_height = buffer->buffer->height;
	wlr_output_transform_coords(buffer->transform, &default_width, &default_height);
	struct wlr_fbox default_box = {
		.width = default_width,
		.height = default_height,
	};

	if (buffer->transform != data->transform) {
		return SCANOUT_INELIGIBLE;
	}

	const struct wlr_output_image_description *img_desc = output_pending_image_description(scene_output->output, state);
	if (!color_management_is_scanout_allowed(img_desc, buffer)) {
		return SCANOUT_INELIGIBLE;
	}

	// We want to ensure optimal buffer selection, but as direct-scanout can be enabled and disabled
	// on a frame-by-frame basis, we wait for a few frames to send the new format recommendations.
	// Maybe we should only send feedback in this case if tests fail.
	if (scene_output->dmabuf_feedback_debounce >= DMABUF_FEEDBACK_DEBOUNCE_FRAMES
			&& buffer->primary_output == scene_output) {
		struct wlr_linux_dmabuf_feedback_v1_init_options options = {
			.main_renderer = scene_output->output->renderer,
			.scanout_primary_output = scene_output->output,
		};

		scene_buffer_send_dmabuf_feedback(scene_output->scene, buffer, &options);
	}

	struct wlr_output_state pending;
	wlr_output_state_init(&pending);
	if (!wlr_output_state_copy(&pending, state)) {
		return SCANOUT_CANDIDATE;
	}

	if (!wlr_fbox_empty(&buffer->src_box) &&
			!wlr_fbox_equal(&buffer->src_box, &default_box)) {
		pending.buffer_src_box = buffer->src_box;
	}

	scene_node_get_extents(node, &pending.buffer_dst_box);
	pending.buffer_dst_box.x -= scene_output->x;
	pending.buffer_dst_box.y -= scene_output->y;

	transform_output_box(&pending.buffer_dst_box, data);

	struct wlr_buffer *wlr_buffer = buffer->buffer;
	struct wlr_client_buffer *client_buffer = wlr_client_buffer_get(wlr_buffer);
	if (client_buffer != NULL && client_buffer->source != NULL && client_buffer->source->n_locks > 0) {
		wlr_buffer = client_buffer->source;
	}

	wlr_output_state_set_buffer(&pending, wlr_buffer);
	if (buffer->wait_timeline != NULL) {
		wlr_output_state_set_wait_timeline(&pending, buffer->wait_timeline, buffer->wait_point);
	}

		if (scene_output->out_timeline) {
		scene_output->out_point++;
		wlr_output_state_set_signal_timeline(&pending, scene_output->out_timeline, scene_output->out_point);
	}

	if (buffer->color_encoding == WLR_COLOR_ENCODING_IDENTITY &&
			buffer->color_range == WLR_COLOR_RANGE_FULL) {
		// IDENTITY+FULL (used for RGB formats) is equivalent to no color
		// representation being set at all.
		wlr_output_state_set_color_encoding_and_range(&pending,
			WLR_COLOR_ENCODING_NONE, WLR_COLOR_RANGE_NONE);
	} else {
		wlr_output_state_set_color_encoding_and_range(&pending,
			buffer->color_encoding, buffer->color_range);
	}

	if (!wlr_output_test_state(scene_output->output, &pending)) {
		wlr_output_state_finish(&pending);
		return SCANOUT_CANDIDATE;
	}

	if (!wlr_output_state_copy(state, &pending)) {
		wlr_output_state_finish(&pending);
		return SCANOUT_CANDIDATE;
	}
	wlr_output_state_finish(&pending);

	struct wlr_scene_output_sample_event sample_event = {
		.output = scene_output,
		.direct_scanout = true,
		.release_timeline = data->output->out_timeline,
		.release_point = data->output->out_point,
	};
	wl_signal_emit_mutable(&buffer->events.output_sample, &sample_event);
	return SCANOUT_SUCCESS;
}

bool wlr_scene_output_needs_frame(struct wlr_scene_output *scene_output) {
	return scene_output->output->needs_frame ||
		!pixman_region32_empty(&scene_output->pending_commit_damage) ||
		scene_output->gamma_lut_changed;
}

bool wlr_scene_output_commit(struct wlr_scene_output *scene_output,
		const struct wlr_scene_output_state_options *options) {
	if (!wlr_scene_output_needs_frame(scene_output)) {
		return true;
	}

	bool ok = false;
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	if (!wlr_scene_output_build_state(scene_output, &state, options)) {
		goto out;
	}

	ok = wlr_output_commit_state(scene_output->output, &state);
	if (!ok) {
		goto out;
	}

out:
	wlr_output_state_finish(&state);
	return ok;
}

static void scene_output_state_attempt_gamma(struct wlr_scene_output *scene_output,
		struct wlr_output_state *state) {
	if (!scene_output->gamma_lut_changed) {
		return;
	}

	struct wlr_output_state gamma_pending = {0};
	if (!wlr_output_state_copy(&gamma_pending, state)) {
		return;
	}

	wlr_output_state_set_color_transform(&gamma_pending, scene_output->gamma_lut_color_transform);
	scene_output->gamma_lut_changed = false;

	if (!wlr_output_test_state(scene_output->output, &gamma_pending)) {
		wlr_gamma_control_v1_send_failed_and_destroy(scene_output->gamma_lut);

		scene_output->gamma_lut = NULL;
		wlr_color_transform_unref(scene_output->gamma_lut_color_transform);
		scene_output->gamma_lut_color_transform = NULL;
		wlr_output_state_finish(&gamma_pending);
		return;
	}

	if (!wlr_output_state_copy(state, &gamma_pending)) {
		scene_output->gamma_lut_changed = true;
	}
	wlr_output_state_finish(&gamma_pending);
}

static bool scene_output_combine_color_transforms(
		struct wlr_scene_output *scene_output, struct wlr_color_transform *supplied,
		const struct wlr_output_image_description *img_desc, bool render_gamma_lut) {
	bool result = false;
	struct wlr_color_transform *color_matrix = NULL;
	struct wlr_color_transform *inv_eotf = NULL;
	struct wlr_color_transform *user_gamma = NULL;

	if (img_desc != NULL) {
		assert(supplied == NULL);
		struct wlr_color_primaries primaries_srgb;
		wlr_color_primaries_from_named(&primaries_srgb, WLR_COLOR_NAMED_PRIMARIES_SRGB);
		struct wlr_color_primaries primaries;
		wlr_color_primaries_from_named(&primaries, img_desc->primaries);
		float matrix[9];
		wlr_color_primaries_transform_absolute_colorimetric(&primaries_srgb, &primaries, matrix);

		struct wlr_color_luminances srgb_lum, dst_lum;
		wlr_color_transfer_function_get_default_luminance(
			WLR_COLOR_TRANSFER_FUNCTION_SRGB, &srgb_lum);
		wlr_color_transfer_function_get_default_luminance(img_desc->transfer_function, &dst_lum);
		float luminance_multiplier = get_luminance_multiplier(&srgb_lum, &dst_lum);
		for (int i = 0; i < 9; ++i) {
			matrix[i] *= luminance_multiplier;
		}

		color_matrix = wlr_color_transform_init_matrix(matrix);
		inv_eotf = wlr_color_transform_init_linear_to_inverse_eotf(img_desc->transfer_function);
		if (color_matrix == NULL || inv_eotf == NULL) {
			goto cleanup_transforms;
		}
	} else if (supplied != NULL) {
		inv_eotf = wlr_color_transform_ref(supplied);
	} else {
		inv_eotf = wlr_color_transform_init_linear_to_inverse_eotf(
			WLR_COLOR_TRANSFER_FUNCTION_GAMMA22);
		if (inv_eotf == NULL) {
			goto cleanup_transforms;
		}
	}

	struct wlr_color_transform *gamma_lut = scene_output->gamma_lut_color_transform;
	if (gamma_lut != NULL && render_gamma_lut) {
		user_gamma = wlr_color_transform_ref(gamma_lut);
	}

	struct wlr_color_transform *combined;
	struct wlr_color_transform *transforms[] = {
		color_matrix,
		inv_eotf,
		user_gamma,
	};
	const size_t transforms_len = sizeof(transforms) / sizeof(transforms[0]);
	if (!color_transform_compose(&combined, transforms, transforms_len)) {
		goto cleanup_transforms;
	}

	wlr_color_transform_unref(scene_output->prev_gamma_lut_color_transform);
	scene_output->prev_gamma_lut_color_transform = gamma_lut ? wlr_color_transform_ref(gamma_lut) : NULL;
	wlr_color_transform_unref(scene_output->prev_supplied_color_transform);
	scene_output->prev_supplied_color_transform = supplied ? wlr_color_transform_ref(supplied) : NULL;
	wlr_color_transform_unref(scene_output->combined_color_transform);
	scene_output->combined_color_transform = combined;

	result = true;

cleanup_transforms:
	wlr_color_transform_unref(color_matrix);
	wlr_color_transform_unref(inv_eotf);
	wlr_color_transform_unref(user_gamma);
	return result;
}

/*
 * [mica] Draw one node of a blur-source tree over its whole extent, ignoring
 * occlusion: windows that cover the wallpaper must not punch holes into the
 * cached blur.
 */
static void scene_blur_source_render_node(struct wlr_scene_node *node,
		struct render_data *data, const struct wlr_box *output_box) {
	if (!node->enabled) {
		return;
	}
	if (node->type == WLR_SCENE_NODE_TREE ||
			node->type == WLR_SCENE_NODE_TRANSFORM) {
		struct wlr_scene_tree *tree = (struct wlr_scene_tree *)node;
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			scene_blur_source_render_node(child, data, output_box);
		}
		return;
	}

	struct wlr_box box;
	if (!scene_node_get_extents(node, &box) ||
			!wlr_box_intersection(&box, &box, output_box)) {
		return;
	}

	pixman_region32_t saved;
	pixman_region32_init(&saved);
	pixman_region32_copy(&saved, &node->visible);
	pixman_region32_fini(&node->visible);
	pixman_region32_init_rect(&node->visible, box.x, box.y, box.width, box.height);

	struct render_list_entry entry = { .node = node };
	scene_entry_render(&entry, data);

	pixman_region32_copy(&node->visible, &saved);
	pixman_region32_fini(&saved);
}

/* Find the blur-source trees under `node` and draw them back to front. */
static void scene_blur_source_render_trees(struct wlr_scene_node *node,
		struct render_data *data, const struct wlr_box *output_box) {
	if (!node->enabled || (node->type != WLR_SCENE_NODE_TREE &&
			node->type != WLR_SCENE_NODE_TRANSFORM)) {
		return;
	}
	struct wlr_scene_tree *tree = (struct wlr_scene_tree *)node;
	if (tree->blur_source) {
		scene_blur_source_render_node(node, data, output_box);
		return;
	}
	struct wlr_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		scene_blur_source_render_trees(child, data, output_box);
	}
}

/*
 * [mica] Rebuild the cached wallpaper blur when the wallpaper, the output
 * size or the blur radius changed. Returns true when the frame must be
 * repainted entirely (the wallpaper was drawn into the framebuffer).
 */
static bool scene_output_update_blur_source(struct wlr_scene_output *scene_output,
		struct render_data *data, int width, int height) {
	struct wlr_scene *scene = scene_output->scene;
	if (!scene_blur_source_is_wallpaper(scene) ||
			!scene_output->output->renderer->features.blur) {
		scene_output->blur_source_valid = false;
		return false;
	}

	float radius = scene->blur.radius * data->scale;
	if (scene_output->blur_source_valid &&
			scene_output->blur_source_gen == scene->blur_source_gen &&
			scene_output->blur_source_width == width &&
			scene_output->blur_source_height == height &&
			scene_output->blur_source_radius == radius) {
		return false;
	}

	data->capturing_blur_source = true;
	wlr_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
		.box = { .width = width, .height = height },
		.color = { .r = 0, .g = 0, .b = 0, .a = 1 },
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});
	struct wlr_box output_box = data->logical;
	scene_blur_source_render_trees(&scene->tree.node, data, &output_box);
	data->capturing_blur_source = false;

	wlr_render_pass_add_blur(data->render_pass, &(struct wlr_render_blur_options){
		.src_box = { .width = width, .height = height },
		.dst_box = { .width = width, .height = height },
		.radius = radius,
		.passes = scene->blur.passes,
		.strength = 1.0f,
		.source_cache_key = (uint64_t)(uintptr_t)scene_output,
		.source_cache_update = true,
	});

	scene_output->blur_source_valid = true;
	scene_output->blur_source_gen = scene->blur_source_gen;
	scene_output->blur_source_width = width;
	scene_output->blur_source_height = height;
	scene_output->blur_source_radius = radius;
	return true;
}

bool wlr_scene_output_build_state(struct wlr_scene_output *scene_output,
		struct wlr_output_state *state, const struct wlr_scene_output_state_options *options) {
	struct wlr_scene_output_state_options default_options = {0};
	if (!options) {
		options = &default_options;
	}
	struct wlr_scene_timer *timer = options->timer;
	struct timespec start_time;
	if (timer) {
		clock_gettime(CLOCK_MONOTONIC, &start_time);
		wlr_scene_timer_finish(timer);
		*timer = (struct wlr_scene_timer){0};
	}

	if ((state->committed & WLR_OUTPUT_STATE_ENABLED) && !state->enabled) {
		// if the state is being disabled, do nothing.
		return true;
	}

	struct wlr_output *output = scene_output->output;
	enum wlr_scene_debug_damage_option debug_damage =
		scene_output->scene->debug_damage_option;

	bool render_gamma_lut = false;
	if (wlr_output_get_gamma_size(output) == 0 && output->renderer->features.output_color_transform) {
		if (scene_output->gamma_lut_color_transform != scene_output->prev_gamma_lut_color_transform) {
			scene_output_damage_whole(scene_output);
		}
		if (scene_output->gamma_lut_color_transform != NULL) {
			render_gamma_lut = true;
		}
	}

	struct render_data render_data = {
		.transform = output->transform,
		.scale = output->scale,
		.logical = { .x = scene_output->x, .y = scene_output->y },
		.output = scene_output,
	};

	int resolution_width, resolution_height;
	output_pending_resolution(output, state,
		&resolution_width, &resolution_height);

	if (state->committed & WLR_OUTPUT_STATE_TRANSFORM) {
		if (render_data.transform != state->transform) {
			scene_output_damage_whole(scene_output);
		}

		render_data.transform = state->transform;
	}

	if (state->committed & WLR_OUTPUT_STATE_SCALE) {
		if (render_data.scale != state->scale) {
			scene_output_damage_whole(scene_output);
		}

		render_data.scale = state->scale;
	}

	render_data.trans_width = resolution_width;
	render_data.trans_height = resolution_height;
	wlr_output_transform_coords(render_data.transform,
		&render_data.trans_width, &render_data.trans_height);

	render_data.logical.width = render_data.trans_width / render_data.scale;
	render_data.logical.height = render_data.trans_height / render_data.scale;

	struct render_list_constructor_data list_con = {
		.box = render_data.logical,
		.render_list = &scene_output->render_list,
		.calculate_visibility = scene_output->scene->calculate_visibility,
		.highlight_transparent_region = scene_output->scene->highlight_transparent_region,
		.fractional_scale = floor(render_data.scale) != render_data.scale,
	};

	list_con.render_list->size = 0;
	scene_nodes_in_box(&scene_output->scene->tree.node, &list_con.box,
		construct_render_list_iterator, &list_con);
	array_realloc(list_con.render_list, list_con.render_list->size);

	struct render_list_entry *list_data = list_con.render_list->data;
	int list_len = list_con.render_list->size / sizeof(*list_data);

	if (debug_damage == WLR_SCENE_DEBUG_DAMAGE_RERENDER) {
		scene_output_damage_whole(scene_output);
	}

	struct timespec now;
	if (debug_damage == WLR_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		struct wl_list *regions = &scene_output->damage_highlight_regions;
		clock_gettime(CLOCK_MONOTONIC, &now);

		// add the current frame's damage if there is damage
		if (!pixman_region32_empty(&scene_output->damage_ring.current)) {
			struct highlight_region *current_damage = calloc(1, sizeof(*current_damage));
			if (current_damage) {
				pixman_region32_init(&current_damage->region);
				pixman_region32_copy(&current_damage->region,
					&scene_output->damage_ring.current);
				current_damage->when = now;
				wl_list_insert(regions, &current_damage->link);
			}
		}

		pixman_region32_t acc_damage;
		pixman_region32_init(&acc_damage);
		struct highlight_region *damage, *tmp_damage;
		wl_list_for_each_safe(damage, tmp_damage, regions, link) {
			// remove overlapping damage regions
			pixman_region32_subtract(&damage->region, &damage->region, &acc_damage);
			pixman_region32_union(&acc_damage, &acc_damage, &damage->region);

			// if this damage is too old or has nothing in it, get rid of it
			struct timespec time_diff;
			timespec_sub(&time_diff, &now, &damage->when);
			if (timespec_to_msec(&time_diff) >= HIGHLIGHT_DAMAGE_FADEOUT_TIME ||
					pixman_region32_empty(&damage->region)) {
				highlight_region_destroy(damage);
			}
		}

		scene_output_damage(scene_output, &acc_damage);
		pixman_region32_fini(&acc_damage);
	}

	wlr_output_state_set_damage(state, &scene_output->pending_commit_damage);

	// We only want to try direct scanout if:
	// - There is only one entry in the render list
	// - There are no color transforms that need to be applied
	// - Damage highlight debugging is not enabled
	enum scene_direct_scanout_result scanout_result = SCANOUT_INELIGIBLE;
	if (options->color_transform == NULL && !render_gamma_lut && list_len == 1
			&& debug_damage != WLR_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		scanout_result = scene_entry_try_direct_scanout(&list_data[0], state, &render_data);
	}

	if (scanout_result == SCANOUT_INELIGIBLE) {
		if (scene_output->dmabuf_feedback_debounce > 0) {
			// We cannot scan out, so count down towards sending composition dmabuf feedback
			scene_output->dmabuf_feedback_debounce--;
		}
	} else if (scene_output->dmabuf_feedback_debounce < DMABUF_FEEDBACK_DEBOUNCE_FRAMES) {
		// We either want to scan out or successfully scanned out, so count up towards sending
		// scanout dmabuf feedback
		scene_output->dmabuf_feedback_debounce++;
	}

	bool scanout = scanout_result == SCANOUT_SUCCESS;
	if (scene_output->prev_scanout != scanout) {
		scene_output->prev_scanout = scanout;
		wlr_log(WLR_DEBUG, "Direct scan-out %s",
			scanout ? "enabled" : "disabled");
	}

	if (scanout) {
		scene_output_state_attempt_gamma(scene_output, state);

		if (timer) {
			struct timespec end_time, duration;
			clock_gettime(CLOCK_MONOTONIC, &end_time);
			timespec_sub(&duration, &end_time, &start_time);
			timer->pre_render_duration = timespec_to_nsec(&duration);
		}
		return true;
	}

	struct wlr_swapchain *swapchain = options->swapchain;
	if (!swapchain) {
		if (!wlr_output_configure_primary_swapchain(output, state, &output->swapchain)) {
			return false;
		}

		swapchain = output->swapchain;
	}

	struct wlr_buffer *buffer = wlr_swapchain_acquire(swapchain);
	if (buffer == NULL) {
		return false;
	}

	assert(buffer->width == resolution_width && buffer->height == resolution_height);

	if (timer) {
		timer->render_timer = wlr_render_timer_create(output->renderer);

		struct timespec end_time, duration;
		clock_gettime(CLOCK_MONOTONIC, &end_time);
		timespec_sub(&duration, &end_time, &start_time);
		timer->pre_render_duration = timespec_to_nsec(&duration);
	}

	if ((render_gamma_lut
			&& scene_output->gamma_lut_color_transform != scene_output->prev_gamma_lut_color_transform)
			|| scene_output->prev_supplied_color_transform != options->color_transform
			|| (state->committed & WLR_OUTPUT_STATE_IMAGE_DESCRIPTION)) {
		const struct wlr_output_image_description *output_description =
			output_pending_image_description(output, state);
		if (!scene_output_combine_color_transforms(scene_output, options->color_transform,
				output_description, render_gamma_lut)) {
			wlr_buffer_unlock(buffer);
			return false;
		}
	}

	scene_output->in_point++;
	struct wlr_render_pass *render_pass = wlr_renderer_begin_buffer_pass(output->renderer, buffer,
			&(struct wlr_buffer_pass_options){
		.timer = timer ? timer->render_timer : NULL,
		.color_transform = scene_output->combined_color_transform,
		.signal_timeline = scene_output->in_timeline,
		.signal_point = scene_output->in_point,
	});
	if (render_pass == NULL) {
		wlr_buffer_unlock(buffer);
		return false;
	}

	render_data.render_pass = render_pass;

	pixman_region32_init(&render_data.damage);
	wlr_damage_ring_rotate_buffer(&scene_output->damage_ring, buffer,
		&render_data.damage);

	if (scene_output_update_blur_source(scene_output, &render_data,
			buffer->width, buffer->height)) {
		pixman_region32_union_rect(&render_data.damage, &render_data.damage,
			0, 0, buffer->width, buffer->height);
	}

	scene_output_expand_blur_damage(scene_output, list_data, list_len, &render_data);

	/*
	 * The blur pass repaints the expanded blur region, which can be larger
	 * than the damage the clients reported. Pass the expanded damage to the
	 * output state so nested backends and partial-damage scanout stay in sync.
	 */
	wlr_output_state_set_damage(state, &render_data.damage);

	pixman_region32_t background;
	pixman_region32_init(&background);
	pixman_region32_copy(&background, &render_data.damage);

	// Cull areas of the background that are occluded by opaque regions of
	// scene nodes above. Those scene nodes will just render atop having us
	// never see the background.
	if (scene_output->scene->calculate_visibility) {
		for (int i = list_len - 1; i >= 0; i--) {
			struct render_list_entry *entry = &list_data[i];

			// We must only cull opaque regions that are visible by the node.
			// The node's visibility will have the knowledge of a black rect
			// that may have been omitted from the render list via the black
			// rect optimization. In order to ensure we don't cull background
			// rendering in that black rect region, consider the node's visibility.
			pixman_region32_t opaque;
			pixman_region32_init(&opaque);
			scene_node_opaque_region(entry->node, &opaque);
			pixman_region32_intersect(&opaque, &opaque, &entry->node->visible);

			pixman_region32_translate(&opaque, -scene_output->x, -scene_output->y);
			logical_to_buffer_coords(&opaque, &render_data, false);
			pixman_region32_subtract(&background, &background, &opaque);
			pixman_region32_fini(&opaque);
		}

		if (floor(render_data.scale) != render_data.scale) {
			wlr_region_expand(&background, &background, 1);

			// reintersect with the damage because we never want to render
			// outside of the damage region
			pixman_region32_intersect(&background, &background, &render_data.damage);
		}
	}

	wlr_render_pass_add_rect(render_pass, &(struct wlr_render_rect_options){
		.box = { .width = buffer->width, .height = buffer->height },
		.color = scene_output->scene->transparent_background
			? (struct wlr_render_color){ .r = 0, .g = 0, .b = 0, .a = 0 }
			: (struct wlr_render_color){ .r = 0, .g = 0, .b = 0, .a = 1 },
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
		.clip = &background,
	});
	pixman_region32_fini(&background);

	for (int i = list_len - 1; i >= 0; i--) {
		struct render_list_entry *entry = &list_data[i];
		scene_entry_render(entry, &render_data);

		if (entry->node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(entry->node);

			// Direct scanout counts up to DMABUF_FEEDBACK_DEBOUNCE_FRAMES before sending new dmabuf
			// feedback, and on composition we wait until it hits zero again. If we knew that an
			// entry could never be a scanout candidate, we could send feedback to it
			// unconditionally without debounce, but for now it is all or nothing
			if (scene_output->dmabuf_feedback_debounce == 0 && buffer->primary_output == scene_output) {
				struct wlr_linux_dmabuf_feedback_v1_init_options options = {
					.main_renderer = output->renderer,
					.scanout_primary_output = NULL,
				};

				scene_buffer_send_dmabuf_feedback(scene_output->scene, buffer, &options);
			}
		}
	}

	if (debug_damage == WLR_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		struct highlight_region *damage;
		wl_list_for_each(damage, &scene_output->damage_highlight_regions, link) {
			struct timespec time_diff;
			timespec_sub(&time_diff, &now, &damage->when);
			int64_t time_diff_ms = timespec_to_msec(&time_diff);
			float alpha = 1.0 - (double)time_diff_ms / HIGHLIGHT_DAMAGE_FADEOUT_TIME;

			wlr_render_pass_add_rect(render_pass, &(struct wlr_render_rect_options){
				.box = { .width = buffer->width, .height = buffer->height },
				.color = { .r = alpha * 0.5, .g = 0, .b = 0, .a = alpha * 0.5 },
				.clip = &damage->region,
			});
		}
	}

	wlr_output_add_software_cursors_to_render_pass(output, render_pass, &render_data.damage);
	pixman_region32_fini(&render_data.damage);

	if (!wlr_render_pass_submit(render_pass)) {
		wlr_buffer_unlock(buffer);

		// if we failed to render the buffer, it will have undefined contents
		// Trash the damage ring
		wlr_damage_ring_add_whole(&scene_output->damage_ring);
		return false;
	}

	wlr_output_state_set_buffer(state, buffer);
	wlr_buffer_unlock(buffer);

	if (scene_output->in_timeline != NULL) {
		wlr_output_state_set_wait_timeline(state, scene_output->in_timeline,
			scene_output->in_point);
		scene_output->out_point++;
		wlr_output_state_set_signal_timeline(state, scene_output->out_timeline,
			scene_output->out_point);
	}

	if (!render_gamma_lut) {
		scene_output_state_attempt_gamma(scene_output, state);
	}

	return true;
}

int64_t wlr_scene_timer_get_duration_ns(struct wlr_scene_timer *timer) {
	int64_t pre_render = timer->pre_render_duration;
	if (!timer->render_timer) {
		return pre_render;
	}
	int64_t render = wlr_render_timer_get_duration_ns(timer->render_timer);
	return render != -1 ? pre_render + render : -1;
}

void wlr_scene_timer_finish(struct wlr_scene_timer *timer) {
	if (timer->render_timer) {
		wlr_render_timer_destroy(timer->render_timer);
	}
}

static void scene_node_send_frame_done(struct wlr_scene_node *node,
		struct wlr_scene_output *scene_output, struct timespec *now) {
	if (!node->enabled) {
		return;
	}

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer =
			wlr_scene_buffer_from_node(node);
		struct wlr_scene_frame_done_event event = {
			.output = scene_output,
			.when = *now,
		};
		wlr_scene_buffer_send_frame_done(scene_buffer, &event);
	} else if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_send_frame_done(child, scene_output, now);
		}
	}
}

void wlr_scene_output_send_frame_done(struct wlr_scene_output *scene_output,
		struct timespec *now) {
	scene_node_send_frame_done(&scene_output->scene->tree.node,
		scene_output, now);
}

static void scene_output_for_each_scene_buffer(const struct wlr_box *output_box,
		struct wlr_scene_node *node,
		wlr_scene_buffer_iterator_func_t user_iterator, void *user_data) {
	if (!node->enabled) {
		return;
	}

	struct wlr_box extents;
	scene_node_get_extents(node, &extents);

	if (!wlr_box_intersects(output_box, &extents)) {
		return;
	}

	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *scene_buffer =
			wlr_scene_buffer_from_node(node);
		user_iterator(scene_buffer, extents.x, extents.y, user_data);
	} else if (scene_node_is_tree(node)) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_output_for_each_scene_buffer(output_box, child,
				user_iterator, user_data);
		}
	}
}

void wlr_scene_output_for_each_buffer(struct wlr_scene_output *scene_output,
		wlr_scene_buffer_iterator_func_t iterator, void *user_data) {
	struct wlr_box box = { .x = scene_output->x, .y = scene_output->y };
	wlr_output_effective_resolution(scene_output->output,
		&box.width, &box.height);
	scene_output_for_each_scene_buffer(&box, &scene_output->scene->tree.node,
		iterator, user_data);
}

void wlr_scene_transform_set_dst_box(struct wlr_scene_transform *transform,
		const struct wlr_box *box) {
	transform->dst_box = *box;

	scene_node_invalidate_layout(&transform->node);
	scene_node_invalidate_bounding_box(&transform->node);
	scene_node_update(&transform->node, NULL);
}

void wlr_scene_transform_set_opacity(struct wlr_scene_transform *transform,
		float opacity) {
	if (opacity < 0.0f) {
		opacity = 0.0f;
	} else if (opacity > 1.0f) {
		opacity = 1.0f;
	}
	if (transform->opacity == opacity) {
		return;
	}
	transform->opacity = opacity;
	scene_node_update(&transform->node, NULL);
}

void wlr_scene_node_get_source_box(struct wlr_scene_node *node, struct wlr_box *box) {
	// We are interested in the pre-transform bounding box
	if (node->type == WLR_SCENE_NODE_TRANSFORM) {
		struct wlr_scene_tree *scene_tree = wlr_scene_tree_from_node(node);
		scene_tree_get_bounding_box_unscaled(scene_tree, box);
	} else {
		scene_node_get_bounding_box_unscaled(node, box);
	}
}


/* [paper-mode] */
void wlr_scene_set_paper_options(struct wlr_scene *scene,
		const struct wlr_scene_paper_options *options) {
	if (!scene) {
		return;
	}
	if (!options) {
		scene->paper = (struct wlr_scene_paper_options){0};
		scene->calculate_visibility = true;
		return;
	}
	scene->paper = *options;
	scene->calculate_visibility = !(options->enabled || (scene->blur.force_transparency && scene->blur.force_opacity < 0.995f));
}

/* [paper-mode] */
void wlr_scene_buffer_set_paper_ssd(struct wlr_scene_buffer *scene_buffer, bool enabled) {
	if (!scene_buffer) {
		return;
	}
	scene_buffer->paper_ssd_titlebar = enabled;
}


/* [rain-glass] */
void wlr_scene_set_rain_options(struct wlr_scene *scene,
		const struct wlr_scene_rain_options *options) {
	if (!scene) {
		return;
	}
	if (!options) {
		scene->rain = (struct wlr_scene_rain_options){0};
	} else {
		float prev_time = scene->rain.time;
		scene->rain = *options;
		if (options->time <= 0.0f && prev_time > 0.0f) {
			scene->rain.time = prev_time;
		}
	}
	scene->calculate_visibility = !(scene->paper.enabled || (scene->blur.force_transparency && scene->blur.force_opacity < 0.995f));
	if (scene->rain.enabled || scene->rain.outdoor_rain) {
		scene->direct_scanout = false;
	}
	struct wlr_scene_output *output;
	wl_list_for_each(output, &scene->outputs, link) {
		wlr_damage_ring_add_whole(&output->damage_ring);
		wlr_output_schedule_frame(output->output);
	}
}

/* [rain-glass] */
void wlr_scene_set_rain_time(struct wlr_scene *scene, float time_sec) {
	if (!scene) {
		return;
	}
	scene->rain.time = time_sec;
}


/* [snow-glass] */
void wlr_scene_set_snow_options(struct wlr_scene *scene,
		const struct wlr_scene_snow_options *options) {
	if (!scene) {
		return;
	}
	if (!options) {
		scene->snow = (struct wlr_scene_snow_options){0};
	} else {
		float prev_time = scene->snow.time;
		scene->snow = *options;
		if (options->time <= 0.0f && prev_time > 0.0f) {
			scene->snow.time = prev_time;
		}
	}
	if (scene->snow.enabled || scene->snow.outdoor_snow) {
		scene->direct_scanout = false;
	}
	struct wlr_scene_output *output;
	wl_list_for_each(output, &scene->outputs, link) {
		wlr_damage_ring_add_whole(&output->damage_ring);
		wlr_output_schedule_frame(output->output);
	}
}

/* [snow-glass] */
void wlr_scene_set_snow_time(struct wlr_scene *scene, float time_sec) {
	if (!scene) {
		return;
	}
	scene->snow.time = time_sec;
}

void wlr_scene_tree_set_corner_radii(struct wlr_scene_tree *tree,
		int top_radius, int bottom_radius, int width, int height) {
	if (!tree) {
		return;
	}
	if (tree->corner_top_radius == top_radius &&
			tree->corner_bottom_radius == bottom_radius &&
			tree->corner_width == width &&
			tree->corner_height == height) {
		return;
	}
	tree->corner_top_radius = top_radius;
	tree->corner_bottom_radius = bottom_radius;
	tree->corner_width = width;
	tree->corner_height = height;
	scene_node_update(&tree->node, NULL);
}

void wlr_scene_tree_set_bottom_corner_radius(struct wlr_scene_tree *tree,
		int radius, int width, int height) {
	wlr_scene_tree_set_corner_radii(tree, 0, radius, width, height);
}
