#ifndef TYPES_WLR_SCENE_H
#define TYPES_WLR_SCENE_H

#include <wlr/types/wlr_scene.h>

struct wlr_scene *scene_node_get_root(struct wlr_scene_node *node);

bool scene_node_is_tree(const struct wlr_scene_node *node);

bool scene_node_get_extents(struct wlr_scene_node *node, struct wlr_box *box);

typedef bool (*scene_node_box_iterator_func_t)(struct wlr_scene_node *node, void *data);

bool scene_nodes_in_box(struct wlr_scene_node *node, struct wlr_box *box,
	scene_node_box_iterator_func_t iterator, void *user_data);

void scene_surface_set_clip(struct wlr_scene_surface *surface, struct wlr_box *clip);

/**
 * Damage the area covered by `region` (in node-local coordinates) on all
 * outputs showing `node`. Used when a scene node's visual state changes
 * without a buffer commit.
 */
void scene_node_damage(struct wlr_scene_node *node,
	const pixman_region32_t *region);

#endif
