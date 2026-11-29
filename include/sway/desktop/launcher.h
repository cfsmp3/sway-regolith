#ifndef _SWAY_LAUNCHER_H
#define _SWAY_LAUNCHER_H

#include <stdlib.h>
#include <wayland-server-core.h>
#include "sway/input/seat.h"

/**
 * How long a launch context lives after it was created, at most.
 */
#define LAUNCHER_CTX_TIMEOUT_MS 90000

/**
 * How long a launch context lives after its first window has been mapped.
 */
#define LAUNCHER_CTX_MAPPED_TIMEOUT_MS 30000

struct sway_container;
struct sway_view;

struct launcher_ctx {
	pid_t pid;
	char *fallback_name;
	struct wlr_xdg_activation_token_v1 *token;
	struct wl_listener token_destroy;
	char *token_name;
	struct sway_seat *seat;
	struct wl_listener seat_destroy;

	bool activated;
	bool had_focused_surface;
	bool mapped; // at least one window of this launch has been mapped

	uint32_t created_msec;
	struct wl_event_source *timer;

	// Processes which have mapped a window for this launch
	struct wl_array pids; // pid_t

	struct wl_list views; // sway_view::launcher_link

	struct sway_node *node;
	struct wl_listener node_destroy;

	struct wl_list link; // sway_server::pending_launcher_ctxs
};

struct launcher_ctx *launcher_ctx_find_pid(pid_t pid);

struct launcher_ctx *launcher_ctx_find_token(const char *token_name);

struct sway_workspace *launcher_ctx_get_workspace(struct launcher_ctx *ctx);

/**
 * Called when a view that belongs to the launch has been placed on a
 * workspace.
 */
void launcher_ctx_handle_map(struct launcher_ctx *ctx, struct sway_view *view);

/**
 * Returns true if the activation token of this context can still be used to
 * activate an already mapped view.
 */
bool launcher_ctx_can_activate(struct launcher_ctx *ctx);

/**
 * Called when the container has been attached to a workspace or sent to the
 * scratchpad. Ends the launch of every view in it which has left the workspace
 * it was placed on.
 */
void launcher_ctx_handle_reparent(struct sway_container *con);

void launcher_ctx_destroy(struct launcher_ctx *ctx);

struct launcher_ctx *launcher_ctx_create_internal(void);

struct launcher_ctx *launcher_ctx_create(
	struct wlr_xdg_activation_token_v1 *token, struct sway_node *node);

const char *launcher_ctx_get_token_name(struct launcher_ctx *ctx);

#endif
