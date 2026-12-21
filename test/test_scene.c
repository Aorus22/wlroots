#include <wlr/types/wlr_scene.h>
#include <types/wlr_scene.h>

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

static bool check_extents(struct wlr_scene_node *node,
		int x_min, int y_min, int x_max, int y_max) {
	struct wlr_box extents;
	if (!scene_node_get_extents(node, &extents)) {
		fprintf(stderr, "Expected non-empty extents\n");
		return false;
	}

	int ext_x_max = extents.x + extents.width;
	int ext_y_max = extents.y + extents.height;

	if (extents.x != x_min || extents.y != y_min ||
			ext_x_max != x_max || ext_y_max != y_max) {
		fprintf(stderr, "Expected extents (%d, %d); (%d, %d), but got (%d, %d); (%d, %d)\n",
				x_min, y_min, x_max, y_max,
				extents.x, extents.y, ext_x_max, ext_y_max);
		return false;
	}

	return true;
}

static bool check_box(const struct wlr_box *box,
		int x, int y, int width, int height) {
	if (box->x != x || box->y != y ||
			box->width != width || box->height != height) {
		fprintf(stderr, "Expected box (%d, %d) %dx%d, but got (%d, %d) %dx%d\n",
			x, y, width, height,
			box->x, box->y, box->width, box->height);
		return false;
	}

	return true;
}

static bool check_node_at(struct wlr_scene_node *root, double lx, double ly,
		struct wlr_scene_node *expected, double nx, double ny) {
	double node_x, node_y;
	struct wlr_scene_node *node = wlr_scene_node_at(root, lx, ly, &node_x, &node_y);

	if (node != expected) {
		fprintf(stderr, "Expected node %p at (%g, %g), but got node %p\n",
				(void *)expected, lx, ly, (void *)node);
		return false;
	}

	if (node == NULL) {
		return true;
	}

	if (node_x != nx || node_y != ny) {
		fprintf(stderr, "Expected node-local coordinates (%g, %g) at (%g, %g), but got (%g, %g)\n",
			nx, ny, lx, ly, node_x, node_y);
		return false;
	}

	return true;
}

static void test_scene_node_extents(struct wlr_scene_node *(*create_node)(
			struct wlr_scene_tree *parent, int width, int height)) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	// An empty tree should have no extents
	struct wlr_box extents;
	assert(!scene_node_get_extents(&scene->tree.node, &extents));

	// Adding a node should update extents
	struct wlr_scene_node *node = create_node(&scene->tree, 5, 7);
	assert(check_extents(&scene->tree.node, 0, 0, 5, 7));

	// Changing the node's position should update extents
	wlr_scene_node_set_position(node, 1, 2);
	assert(check_extents(&scene->tree.node, 1, 2, 6, 9));

	// Adding another node should combine the extents
	struct wlr_scene_node *second_node = create_node(&scene->tree, 11, 23);
	assert(check_extents(&scene->tree.node, 0, 0, 11, 23));

	// Moving the second node so that it doesn't overlap should grow the extents
	wlr_scene_node_set_position(second_node, 10, 10);
	assert(check_extents(&scene->tree.node, 1, 2, 21, 33));

	// Removing the second node should restore the previous extents
	wlr_scene_node_destroy(second_node);
	assert(check_extents(&scene->tree.node, 1, 2, 6, 9));

	// Disabling the first node should clear the extents
	wlr_scene_node_set_enabled(node, false);
	assert(!scene_node_get_extents(&scene->tree.node, &extents));

	// Enabling the first node again should restore the extents
	wlr_scene_node_set_enabled(node, true);
	assert(check_extents(&scene->tree.node, 1, 2, 6, 9));

	// Removing the first node should clear the extents
	wlr_scene_node_destroy(node);
	assert(!scene_node_get_extents(&scene->tree.node, &extents));

	wlr_scene_node_destroy(&scene->tree.node);
}

static struct wlr_scene_node *create_scene_rect(
		struct wlr_scene_tree *parent, int width, int height) {
	return &wlr_scene_rect_create(parent, width, height, (float[4]){0})->node;
}

static struct wlr_scene_node *create_scene_tree_with_rect(
		struct wlr_scene_tree *parent, int width, int height) {
	struct wlr_scene_tree *tree = wlr_scene_tree_create(parent);
	wlr_scene_rect_create(tree, width, height, (float[4]){0});
	return &tree->node;
}

static struct wlr_scene_node *create_deep_scene_tree_with_rect(
		struct wlr_scene_tree *parent, int width, int height) {
	struct wlr_scene_tree *tree1 = wlr_scene_tree_create(parent);
	struct wlr_scene_tree *tree2 = wlr_scene_tree_create(tree1);
	wlr_scene_rect_create(tree2, width, height, (float[4]){0});
	return &tree1->node;
}

static void test_scene_rect_extents(void) {
	test_scene_node_extents(create_scene_rect);
}

static void test_scene_tree_extents(void) {
	test_scene_node_extents(create_scene_tree_with_rect);
}

static void test_deep_scene_tree_extents(void) {
	test_scene_node_extents(create_deep_scene_tree_with_rect);
}

static void test_scene_extents_negative_coords(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	create_scene_rect(&scene->tree, 10, 10);

	struct wlr_scene_node *left_top = create_scene_rect(&scene->tree, 10, 10);
	wlr_scene_node_set_position(left_top, -5, -8);

	struct wlr_scene_node *right_bottom = create_scene_rect(&scene->tree, 10, 10);
	wlr_scene_node_set_position(right_bottom, 20, 25);

	assert(check_extents(&scene->tree.node, -5, -8, 30, 35));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Resizing a rect should update the extents.
static void test_scene_extents_rect_set_size(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_rect *rect = wlr_scene_rect_create(&scene->tree, 5, 5, (float[4]){0});
	assert(check_extents(&scene->tree.node, 0, 0, 5, 5));

	wlr_scene_rect_set_size(rect, 20, 30);
	assert(check_extents(&scene->tree.node, 0, 0, 20, 30));

	wlr_scene_rect_set_size(rect, 2, 3);
	assert(check_extents(&scene->tree.node, 0, 0, 2, 3));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Reparenting a node should update the extents of both the old and the new
// parent
static void test_scene_extents_reparent(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_tree *tree_a = wlr_scene_tree_create(&scene->tree);
	wlr_scene_node_set_position(&tree_a->node, 100, 100);

	struct wlr_scene_tree *tree_b = wlr_scene_tree_create(&scene->tree);

	struct wlr_scene_node *rect = create_scene_rect(tree_a, 10, 10);
	assert(check_extents(&scene->tree.node, 100, 100, 110, 110));
	assert(check_extents(&tree_a->node, 100, 100, 110, 110));

	wlr_scene_node_reparent(rect, tree_b);
	assert(check_extents(&scene->tree.node, 0, 0, 10, 10));
	assert(check_extents(&tree_b->node, 0, 0, 10, 10));
	assert(!scene_node_get_extents(&tree_a->node, &(struct wlr_box){0}));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Extents are reported in layout coordinates
static void test_scene_extents_nested_offset(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_tree *tree = wlr_scene_tree_create(&scene->tree);
	wlr_scene_node_set_position(&tree->node, 10, 20);

	struct wlr_scene_node *rect = create_scene_rect(tree, 5, 5);
	wlr_scene_node_set_position(rect, 3, 4);

	assert(check_extents(&scene->tree.node, 13, 24, 18, 29));
	assert(check_extents(&tree->node, 13, 24, 18, 29));

	// Moving the intermediate tree shifts the layout-space extents.
	wlr_scene_node_set_position(&tree->node, 0, 0);
	assert(check_extents(&scene->tree.node, 3, 4, 8, 9));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Toggling the enabled state of an intermediate tree updates the ancestors.
static void test_scene_extents_toggle_nested(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_tree *outer = wlr_scene_tree_create(&scene->tree);
	struct wlr_scene_tree *inner = wlr_scene_tree_create(outer);
	create_scene_rect(&scene->tree, 3, 3);
	create_scene_rect(inner, 50, 60);

	assert(check_extents(&scene->tree.node, 0, 0, 50, 60));

	wlr_scene_node_set_enabled(&inner->node, false);
	assert(check_extents(&scene->tree.node, 0, 0, 3, 3));
	assert(!scene_node_get_extents(&outer->node, &(struct wlr_box){0}));

	wlr_scene_node_set_enabled(&inner->node, true);
	assert(check_extents(&scene->tree.node, 0, 0, 50, 60));

	wlr_scene_node_destroy(&scene->tree.node);
}

#define MAX_VISITS 8

struct visit {
	struct wlr_scene_node *node;
};

struct visit_data {
	struct visit visits[MAX_VISITS];
	size_t len;
	// If non-NULL, the iterator stops once this node has been visited
	struct wlr_scene_node *stop_at;
};

static bool collect_iterator(struct wlr_scene_node *node, void *data) {
	struct visit_data *visit_data = data;

	if (visit_data->len < MAX_VISITS) {
		visit_data->visits[visit_data->len] = (struct visit){
			.node = node,
		};
	}
	visit_data->len++;

	return visit_data->stop_at == node;
}

static bool check_visit(struct visit_data *visit_data, size_t index,
		struct wlr_scene_node *node) {
	if (index >= visit_data->len || index >= MAX_VISITS) {
		fprintf(stderr, "Expected at least %zu visits, but got %zu\n",
			index + 1, visit_data->len);
		return false;
	}

	struct visit *visit = &visit_data->visits[index];
	if (visit->node != node) {
		fprintf(stderr, "Expected visit %zu to be node %p, but got node %p\n",
			index, (void *)node, (void *)visit->node);
		return false;
	}

	return true;
}

// Only nodes intersecting the box are visited, in layout coordinates
static void test_nodes_in_box_intersection(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_node *inside = create_scene_rect(&scene->tree, 10, 10);
	struct wlr_scene_node *outside = create_scene_rect(&scene->tree, 10, 10);
	wlr_scene_node_set_position(outside, 100, 100);

	struct visit_data visit_data = {0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 10, 10 }, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, inside));

	// A box touching the right edge of a node doesn't intersect it
	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 10, 0, 10, 10 }, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	// A single pixel overlap is enough
	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 9, 9, 1, 1 }, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, inside));

	// An empty box never intersects anything
	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 0, 0 }, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	// A box large enough covers both nodes
	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 200, 200 }, collect_iterator, &visit_data));
	assert(visit_data.len == 2);

	wlr_scene_node_destroy(&scene->tree.node);
}

// Zero-sized nodes are never visited
static void test_nodes_in_box_empty_node(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	create_scene_rect(&scene->tree, 0, 0);

	struct visit_data visit_data = {0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 10, 10 }, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	wlr_scene_node_destroy(&scene->tree.node);
}

// Buffer nodes are visited, using their destination size
static void test_nodes_in_box_buffer(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_buffer *buffer = wlr_scene_buffer_create(&scene->tree, NULL);
	assert(buffer);

	// A buffer without a buffer nor a destination size has no size
	struct visit_data visit_data = {0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 100, 100 }, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	wlr_scene_buffer_set_dest_size(buffer, 10, 10);
	wlr_scene_node_set_position(&buffer->node, 5, 5);

	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 100, 100 }, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, &buffer->node));
	assert(check_extents(&buffer->node, 5, 5, 15, 15));

	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 5, 5 }, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	wlr_scene_node_destroy(&scene->tree.node);
}

// Nodes are visited from top to bottom
static void test_nodes_in_box_order(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_node *bottom = create_scene_rect(&scene->tree, 10, 10);
	struct wlr_scene_node *middle = create_scene_rect(&scene->tree, 10, 10);
	struct wlr_scene_node *top = create_scene_rect(&scene->tree, 10, 10);

	struct visit_data visit_data = {0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 10, 10 }, collect_iterator, &visit_data));
	assert(visit_data.len == 3);
	assert(check_visit(&visit_data, 0, top));
	assert(check_visit(&visit_data, 1, middle));
	assert(check_visit(&visit_data, 2, bottom));

	// Restacking changes the order
	wlr_scene_node_raise_to_top(bottom);

	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 10, 10 }, collect_iterator, &visit_data));
	assert(visit_data.len == 3);
	assert(check_visit(&visit_data, 0, bottom));
	assert(check_visit(&visit_data, 1, top));
	assert(check_visit(&visit_data, 2, middle));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Tree nodes are descended into, but never passed to the iterator themselves
static void test_nodes_in_box_nested(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_tree *outer = wlr_scene_tree_create(&scene->tree);
	wlr_scene_node_set_position(&outer->node, 10, 20);

	struct wlr_scene_tree *inner = wlr_scene_tree_create(outer);
	wlr_scene_node_set_position(&inner->node, 3, 4);

	struct wlr_scene_node *rect = create_scene_rect(inner, 5, 5);
	wlr_scene_node_set_position(rect, 1, 1);

	struct visit_data visit_data = {0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 100, 100 }, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, rect));
	assert(check_extents(rect, 14, 25, 19, 30));

	// The box is in layout coordinates, not relative to the node
	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node,
		&(struct wlr_box){ 0, 0, 14, 25 }, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	// Starting from a nested tree offsets the coordinates the same way
	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&inner->node,
		&(struct wlr_box){ 0, 0, 100, 100 }, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, rect));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Only the nodes below the starting node are visited
static void test_nodes_in_box_subtree(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	create_scene_rect(&scene->tree, 10, 10);

	struct wlr_scene_tree *tree = wlr_scene_tree_create(&scene->tree);
	struct wlr_scene_node *child = create_scene_rect(tree, 10, 10);

	struct visit_data visit_data = {0};
	assert(!scene_nodes_in_box(&tree->node,
		&(struct wlr_box){ 0, 0, 10, 10 }, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, child));

	// A leaf node can be used as the starting node too
	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(child,
		&(struct wlr_box){ 0, 0, 10, 10 }, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, child));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Disabled nodes and the children of disabled trees are skipped
static void test_nodes_in_box_disabled(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_node *rect = create_scene_rect(&scene->tree, 10, 10);

	struct wlr_scene_tree *tree = wlr_scene_tree_create(&scene->tree);
	struct wlr_scene_node *child = create_scene_rect(tree, 10, 10);

	struct wlr_box box = { 0, 0, 10, 10 };

	wlr_scene_node_set_enabled(rect, false);

	struct visit_data visit_data = {0};
	assert(!scene_nodes_in_box(&scene->tree.node, &box, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, child));

	// Disabling the tree hides its children
	wlr_scene_node_set_enabled(&tree->node, false);

	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node, &box, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	// The starting node itself is checked as well
	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&tree->node, &box, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(rect, &box, collect_iterator, &visit_data));
	assert(visit_data.len == 0);

	wlr_scene_node_set_enabled(&tree->node, true);

	visit_data = (struct visit_data){0};
	assert(!scene_nodes_in_box(&scene->tree.node, &box, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, child));

	wlr_scene_node_destroy(&scene->tree.node);
}

// An iterator returning true stops the iteration
static void test_nodes_in_box_early_exit(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_tree *tree = wlr_scene_tree_create(&scene->tree);
	struct wlr_scene_node *bottom = create_scene_rect(tree, 10, 10);
	struct wlr_scene_node *middle = create_scene_rect(tree, 10, 10);
	struct wlr_scene_node *top = create_scene_rect(tree, 10, 10);

	struct wlr_box box = { 0, 0, 10, 10 };

	// Stopping at the topmost node visits nothing else
	struct visit_data visit_data = { .stop_at = top };
	assert(scene_nodes_in_box(&scene->tree.node, &box, collect_iterator, &visit_data));
	assert(visit_data.len == 1);
	assert(check_visit(&visit_data, 0, top));

	// Stopping in the middle unwinds through the parent trees
	visit_data = (struct visit_data){ .stop_at = middle };
	assert(scene_nodes_in_box(&scene->tree.node, &box, collect_iterator, &visit_data));
	assert(visit_data.len == 2);
	assert(check_visit(&visit_data, 0, top));
	assert(check_visit(&visit_data, 1, middle));

	// Stopping at the last node still reports that the iteration was stopped
	visit_data = (struct visit_data){ .stop_at = bottom };
	assert(scene_nodes_in_box(&scene->tree.node, &box, collect_iterator, &visit_data));
	assert(visit_data.len == 3);

	wlr_scene_node_destroy(&scene->tree.node);
}

static void test_transformed_scene_rect_quadrants(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	struct wlr_scene_node *q0 = create_scene_rect(&transform->tree, 8, 6);
	wlr_scene_node_set_position(q0, 0, 0);

	struct wlr_scene_node *q1 = create_scene_rect(&transform->tree, 8, 6);
	wlr_scene_node_set_position(q1, 8, 0);

	struct wlr_scene_node *q2 = create_scene_rect(&transform->tree, 8, 6);
	wlr_scene_node_set_position(q2, 8, 6);

	struct wlr_scene_node *q3 = create_scene_rect(&transform->tree, 8, 6);
	wlr_scene_node_set_position(q3, 0, 6);

	assert(check_extents(q0, 0, 0, 8, 6));
	assert(check_extents(q1, 8, 0, 16, 6));
	assert(check_extents(q2, 8, 6, 16, 12));
	assert(check_extents(q3, 0, 6, 8, 12));

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 16,
		.height = 12,
	});

	assert(check_extents(q0, 0, 0, 8, 6));
	assert(check_extents(q1, 8, 0, 16, 6));
	assert(check_extents(q2, 8, 6, 16, 12));
	assert(check_extents(q3, 0, 6, 8, 12));

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 32,
		.height = 24,
	});

	assert(check_extents(q0, 0, 0, 16, 12));
	assert(check_extents(q1, 16, 0, 32, 12));
	assert(check_extents(q2, 16, 12, 32, 24));
	assert(check_extents(q3, 0, 12, 16, 24));

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.x = 1,
		.y = 1,
		.width = 32,
		.height = 24,
	});

	assert(check_extents(q0, 1, 1, 17, 13));
	assert(check_extents(q1, 17, 1, 33, 13));
	assert(check_extents(q2, 17, 13, 33, 25));
	assert(check_extents(q3, 1, 13, 17, 25));

	wlr_scene_node_destroy(&scene->tree.node);
}

// A transform without a dst_box behaves like a plain tree
static void test_transformed_scene_empty_dst_box(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);
	wlr_scene_node_set_position(&transform->node, 10, 20);

	struct wlr_scene_node *rect = create_scene_rect(&transform->tree, 8, 8);
	wlr_scene_node_set_position(rect, 2, 3);

	assert(check_extents(rect, 12, 23, 20, 31));
	assert(check_extents(&transform->node, 12, 23, 20, 31));

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 16,
		.height = 16,
	});
	assert(check_extents(rect, 12, 23, 28, 39));

	// Clearing the dst_box restores the identity transform
	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){0});
	assert(check_extents(rect, 12, 23, 20, 31));
	assert(check_extents(&transform->node, 12, 23, 20, 31));

	wlr_scene_node_destroy(&scene->tree.node);
}

// The source box of a transform is the bounding box of its children
static void test_transformed_scene_source_box(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 32,
		.height = 32,
	});

	struct wlr_scene_node *rect = create_scene_rect(&transform->tree, 8, 6);
	wlr_scene_node_set_position(rect, 4, 2);

	struct wlr_box box;
	wlr_scene_node_get_source_box(&transform->node, &box);
	assert(check_box(&box, 4, 2, 8, 6));

	wlr_scene_rect_set_size(wlr_scene_rect_from_node(rect), 16, 12);
	wlr_scene_node_get_source_box(&transform->node, &box);
	assert(check_box(&box, 4, 2, 16, 12));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Adding a child that grows the source box changes the scale of its siblings
static void test_transformed_scene_add_child(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 16,
		.height = 16,
	});

	struct wlr_scene_node *a = create_scene_rect(&transform->tree, 8, 8);
	assert(check_extents(a, 0, 0, 16, 16));

	struct wlr_scene_node *b = create_scene_rect(&transform->tree, 8, 8);
	wlr_scene_node_set_position(b, 8, 8);

	assert(check_extents(b, 8, 8, 16, 16));
	assert(check_extents(a, 0, 0, 8, 8));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Resizing the only child changes the scale of that child
static void test_transformed_scene_resize_child(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 16,
		.height = 16,
	});

	struct wlr_scene_rect *rect = wlr_scene_rect_create(&transform->tree,
		8, 8, (float[4]){0});
	assert(check_extents(&rect->node, 0, 0, 16, 16));

	// The rect always fills the dst_box
	wlr_scene_rect_set_size(rect, 16, 16);
	assert(check_extents(&rect->node, 0, 0, 16, 16));

	wlr_scene_rect_set_size(rect, 4, 4);
	assert(check_extents(&rect->node, 0, 0, 16, 16));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Moving a child that changes the source box changes the scale of its siblings
static void test_transformed_scene_move_child(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	struct wlr_scene_node *a = create_scene_rect(&transform->tree, 8, 8);
	struct wlr_scene_node *b = create_scene_rect(&transform->tree, 8, 8);
	wlr_scene_node_set_position(b, 8, 8);

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 16,
		.height = 16,
	});

	assert(check_extents(a, 0, 0, 8, 8));
	assert(check_extents(b, 8, 8, 16, 16));

	wlr_scene_node_set_position(b, 24, 24);

	assert(check_extents(b, 12, 12, 16, 16));
	assert(check_extents(a, 0, 0, 4, 4));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Disabling or destroying a child that shrinks the source box changes the
// scale of its siblings
static void test_transformed_scene_remove_child(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	struct wlr_scene_node *a = create_scene_rect(&transform->tree, 8, 8);
	struct wlr_scene_node *b = create_scene_rect(&transform->tree, 8, 8);
	wlr_scene_node_set_position(b, 8, 8);

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 16,
		.height = 16,
	});

	assert(check_extents(a, 0, 0, 8, 8));

	wlr_scene_node_set_enabled(b, false);
	assert(check_extents(a, 0, 0, 16, 16));

	wlr_scene_node_set_enabled(b, true);
	assert(check_extents(a, 0, 0, 8, 8));

	wlr_scene_node_destroy(b);
	assert(check_extents(a, 0, 0, 16, 16));

	wlr_scene_node_destroy(&scene->tree.node);
}

// The extents of a plain tree within a scaled transform are scaled, including
// the offset of the tree's children
static void test_transformed_scene_nested_tree(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	create_scene_rect(&transform->tree, 10, 10);

	struct wlr_scene_tree *tree = wlr_scene_tree_create(&transform->tree);
	struct wlr_scene_node *rect = create_scene_rect(tree, 10, 10);
	wlr_scene_node_set_position(rect, 10, 10);

	// The source box is 20x20, so the scale is 2
	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 40,
		.height = 40,
	});

	assert(check_extents(rect, 20, 20, 40, 40));
	assert(check_extents(&tree->node, 20, 20, 40, 40));

	assert(check_node_at(&scene->tree.node, 35, 35, rect, 7.5, 7.5));

	wlr_scene_node_destroy(&scene->tree.node);
}

// The extents of a transform within a scaled transform are scaled, including
// the dst_box offset
static void test_transformed_scene_nested_transform(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *outer = wlr_scene_transform_create(&scene->tree);
	assert(outer);

	struct wlr_scene_node *outer_rect = create_scene_rect(&outer->tree, 10, 10);

	struct wlr_scene_transform *inner = wlr_scene_transform_create(&outer->tree);
	assert(inner);

	struct wlr_scene_node *inner_rect = create_scene_rect(&inner->tree, 20, 20);

	// The inner rect is scaled by 1/4 into the inner dst_box
	wlr_scene_transform_set_dst_box(inner, &(struct wlr_box){
		.x = 5,
		.y = 5,
		.width = 5,
		.height = 5,
	});

	// The outer source box is 10x10, so the outer scale is 2
	wlr_scene_transform_set_dst_box(outer, &(struct wlr_box){
		.width = 20,
		.height = 20,
	});

	assert(check_extents(outer_rect, 0, 0, 20, 20));
	assert(check_extents(inner_rect, 10, 10, 20, 20));
	assert(check_extents(&inner->node, 10, 10, 20, 20));
	assert(check_extents(&outer->node, 0, 0, 20, 20));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Adjacent children are scaled such that they still tile the dst_box without
// gaps or overlaps, even when the scale is not an integer
static void test_transformed_scene_fractional_scale(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	struct wlr_scene_node *a = create_scene_rect(&transform->tree, 5, 15);
	struct wlr_scene_node *b = create_scene_rect(&transform->tree, 5, 15);
	wlr_scene_node_set_position(b, 5, 0);
	struct wlr_scene_node *c = create_scene_rect(&transform->tree, 5, 15);
	wlr_scene_node_set_position(c, 10, 0);

	// The scale is 2/3, so the edges at 5 and 10 map to 3.33 and 6.67
	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.width = 10,
		.height = 10,
	});

	assert(check_extents(a, 0, 0, 3, 10));
	assert(check_extents(b, 3, 0, 7, 10));
	assert(check_extents(c, 7, 0, 10, 10));

	wlr_scene_node_destroy(&scene->tree.node);
}

// Node-local coordinates returned by wlr_scene_node_at are in the node's own
// coordinate space, i.e. before scaling
static void test_transformed_scene_node_at(void) {
	struct wlr_scene *scene = wlr_scene_create();
	assert(scene);

	struct wlr_scene_transform *transform = wlr_scene_transform_create(&scene->tree);
	assert(transform);

	struct wlr_scene_node *rect = create_scene_rect(&transform->tree, 10, 10);

	wlr_scene_transform_set_dst_box(transform, &(struct wlr_box){
		.x = 4,
		.y = 4,
		.width = 20,
		.height = 20,
	});

	assert(check_extents(rect, 4, 4, 24, 24));

	assert(check_node_at(&scene->tree.node, 2, 2, NULL, 0, 0));
	assert(check_node_at(&scene->tree.node, 4, 4, rect, 0, 0));
	assert(check_node_at(&scene->tree.node, 14, 14, rect, 5, 5));
	assert(check_node_at(&scene->tree.node, 23, 23, rect, 9.5, 9.5));
	assert(check_node_at(&scene->tree.node, 24, 24, NULL, 0, 0));

	wlr_scene_node_destroy(&scene->tree.node);
}

int main(void) {
#ifdef NDEBUG
	fprintf(stderr, "NDEBUG must be disabled for tests\n");
	return 1;
#endif

	test_scene_rect_extents();
	test_scene_tree_extents();
	test_deep_scene_tree_extents();
	test_scene_extents_negative_coords();
	test_scene_extents_rect_set_size();
	test_scene_extents_reparent();
	test_scene_extents_nested_offset();
	test_scene_extents_toggle_nested();
	test_nodes_in_box_intersection();
	test_nodes_in_box_empty_node();
	test_nodes_in_box_buffer();
	test_nodes_in_box_order();
	test_nodes_in_box_nested();
	test_nodes_in_box_subtree();
	test_nodes_in_box_disabled();
	test_nodes_in_box_early_exit();
	test_transformed_scene_rect_quadrants();
	test_transformed_scene_empty_dst_box();
	test_transformed_scene_source_box();
	test_transformed_scene_add_child();
	test_transformed_scene_resize_child();
	test_transformed_scene_move_child();
	test_transformed_scene_remove_child();
	test_transformed_scene_nested_tree();
	test_transformed_scene_nested_transform();
	test_transformed_scene_fractional_scale();
	test_transformed_scene_node_at();

	return 0;
}
