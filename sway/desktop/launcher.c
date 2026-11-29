#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include "sway/input/seat.h"
#include "sway/output.h"
#include "sway/desktop/launcher.h"
#include "sway/server.h"
#include "sway/tree/node.h"
#include "sway/tree/container.h"
#include "sway/tree/workspace.h"
#include "sway/tree/root.h"
#include "sway/tree/view.h"
#include "log.h"

static uint32_t get_current_time_msec(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/**
 * Get the pid of a parent process given the pid of a child process.
 *
 * Returns the parent pid or NULL if the parent pid cannot be determined.
 */
static pid_t get_parent_pid(pid_t child) {
	int parent = -1;
	char file_name[100];
	char buffer[1024];
	FILE *stat = NULL;

	snprintf(file_name, sizeof(file_name), "/proc/%d/stat", child);

	if ((stat = fopen(file_name, "r"))) {
		size_t len = fread(buffer, 1, sizeof(buffer) - 1, stat);
		buffer[len] = '\0';
		fclose(stat);

		// The executable name is enclosed in parentheses and may contain
		// spaces and parentheses itself: the state and the parent pid follow
		// the last closing parenthesis
		char *fields = strrchr(buffer, ')');
		if (!fields || sscanf(fields + 1, " %*c %d", &parent) != 1) {
			parent = -1;
		}
	}

	if (parent) {
		return (parent == child) ? -1 : parent;
	}

	return -1;
}

void launcher_ctx_destroy(struct launcher_ctx *ctx) {
	if (ctx == NULL) {
		return;
	}
	struct sway_view *view, *tmp_view;
	wl_list_for_each_safe(view, tmp_view, &ctx->views, launcher_link) {
		view_assign_ctx(view, NULL);
	}
	wl_list_remove(&ctx->node_destroy.link);
	wl_list_remove(&ctx->token_destroy.link);
	if (ctx->seat) {
		wl_list_remove(&ctx->seat_destroy.link);
	}
	wl_list_remove(&ctx->link);
	wl_event_source_remove(ctx->timer);
	wlr_xdg_activation_token_v1_destroy(ctx->token);
	wl_array_release(&ctx->pids);
	free(ctx->token_name);
	free(ctx->fallback_name);
	free(ctx);
}

static bool ctx_has_pid(struct launcher_ctx *ctx, pid_t pid) {
	pid_t *ctx_pid;
	wl_array_for_each(ctx_pid, &ctx->pids) {
		if (*ctx_pid == pid) {
			return true;
		}
	}
	return false;
}

struct launcher_ctx *launcher_ctx_find_pid(pid_t pid) {
	if (pid <= 0 || wl_list_empty(&server.pending_launcher_ctxs)) {
		return NULL;
	}

	sway_log(SWAY_DEBUG, "Looking up workspace for pid %d", pid);

	// The closest process among the pid and its ancestors which is known to
	// a launch: the launched process, or a process which has already mapped a
	// window for it
	struct launcher_ctx *ctx = NULL;
	do {
		wl_list_for_each(ctx, &server.pending_launcher_ctxs, link) {
			if (pid == ctx->pid || ctx_has_pid(ctx, pid)) {
				sway_log(SWAY_DEBUG,
					"found %s match for pid %d: %s",
					node_type_to_str(ctx->node->type), pid, node_get_name(ctx->node));
				return ctx;
			}
		}
		pid = get_parent_pid(pid);
	} while (pid > 1);

	return NULL;
}

struct launcher_ctx *launcher_ctx_find_token(const char *token_name) {
	struct launcher_ctx *ctx;
	wl_list_for_each(ctx, &server.pending_launcher_ctxs, link) {
		if (strcmp(ctx->token_name, token_name) == 0) {
			return ctx;
		}
	}
	return NULL;
}

static void ctx_set_workspace(struct launcher_ctx *ctx,
		struct sway_workspace *ws) {
	wl_list_remove(&ctx->node_destroy.link);
	ctx->node = &ws->node;
	wl_signal_add(&ctx->node->events.destroy, &ctx->node_destroy);
}

struct sway_workspace *launcher_ctx_get_workspace(
		struct launcher_ctx *ctx) {
	struct sway_workspace *ws = NULL;
	struct sway_output *output = NULL;

	switch (ctx->node->type) {
	case N_CONTAINER:
		// Unimplemented
		// TODO: add container matching?
		ws = ctx->node->sway_container->pending.workspace;
		break;
	case N_WORKSPACE:
		ws = ctx->node->sway_workspace;
		break;
	case N_OUTPUT:
		output = ctx->node->sway_output;
		ws = workspace_by_name(ctx->fallback_name);
		if (!ws) {
			sway_log(SWAY_DEBUG,
					"Creating workspace %s for pid %d because it disappeared",
					ctx->fallback_name, ctx->pid);
			if (!output->enabled) {
				sway_log(SWAY_DEBUG,
						"Workspace output %s is disabled, trying another one",
						output->wlr_output->name);
				output = NULL;
			}
			ws = workspace_create(output, ctx->fallback_name);
		}
		break;
	case N_ROOT:
		ws = workspace_by_name(ctx->fallback_name);
		if (!ws) {
			ws = workspace_create(NULL, ctx->fallback_name);
		}
		break;
	}

	// Follow the (re)created workspace for the rest of the launch
	if (ws && ctx->node != &ws->node) {
		ctx_set_workspace(ctx, ws);
	}

	return ws;
}

static int ctx_handle_timeout(void *data) {
	struct launcher_ctx *ctx = data;
	sway_log(SWAY_DEBUG, "Launch context for pid %d has expired", ctx->pid);
	launcher_ctx_destroy(ctx);
	return 0;
}

void launcher_ctx_handle_map(struct launcher_ctx *ctx, struct sway_view *view) {
	view->launcher_workspace = view->container->pending.workspace;

	// Later windows of the same process belong to the launch, even if the
	// process was not started by sway
	if (view->pid > 0 && view->pid != ctx->pid && !ctx_has_pid(ctx, view->pid)) {
		pid_t *pid = wl_array_add(&ctx->pids, sizeof(*pid));
		if (pid) {
			*pid = view->pid;
		}
	}

	if (ctx->mapped) {
		return;
	}
	ctx->mapped = true;

	// The launch ends some time after its first window has been mapped, but
	// no later than its maximum lifetime
	uint32_t elapsed = get_current_time_msec() - ctx->created_msec;
	uint32_t timeout = 0;
	if (elapsed < LAUNCHER_CTX_TIMEOUT_MS) {
		timeout = LAUNCHER_CTX_TIMEOUT_MS - elapsed;
	}
	if (timeout > LAUNCHER_CTX_MAPPED_TIMEOUT_MS) {
		timeout = LAUNCHER_CTX_MAPPED_TIMEOUT_MS;
	}
	// A timeout of 0 would disarm the timer
	wl_event_source_timer_update(ctx->timer, timeout > 0 ? timeout : 1);
}

bool launcher_ctx_can_activate(struct launcher_ctx *ctx) {
	// Tokens could not be used for activation once they had been used, once
	// a window of the launch had been mapped, or after the usual token timeout
	return !ctx->activated && !ctx->mapped &&
		get_current_time_msec() - ctx->created_msec <
		LAUNCHER_CTX_MAPPED_TIMEOUT_MS;
}

static void check_view_moved(struct sway_container *con, void *data) {
	bool scratchpad = *(bool *)data;
	struct sway_view *view = con->view;
	if (!view || !view->ctx || !view->launcher_workspace) {
		return;
	}
	struct sway_workspace *ws = con->pending.workspace;
	if (!scratchpad && (!ws || ws == view->launcher_workspace)) {
		// Still on its workspace, or only detached for a moment while the
		// tree is being rearranged
		return;
	}
	sway_log(SWAY_DEBUG, "Ending launch context for pid %d: one of its "
		"windows has left its workspace", view->ctx->pid);
	launcher_ctx_destroy(view->ctx);
}

void launcher_ctx_handle_reparent(struct sway_container *con) {
	if (wl_list_empty(&server.pending_launcher_ctxs)) {
		return;
	}
	struct sway_container *toplevel = con;
	while (toplevel->pending.parent) {
		toplevel = toplevel->pending.parent;
	}
	bool scratchpad = toplevel->scratchpad;

	// A window that leaves its workspace ends its launch right away, even if
	// it is moved back afterwards
	check_view_moved(con, &scratchpad);
	container_for_each_child(con, check_view_moved, &scratchpad);
}

static void ctx_handle_node_destroy(struct wl_listener *listener, void *data) {
	struct launcher_ctx *ctx = wl_container_of(listener, ctx, node_destroy);
	switch (ctx->node->type) {
	case N_CONTAINER:
		// Unimplemented
		break;
	case N_WORKSPACE:;
		struct sway_workspace *ws = ctx->node->sway_workspace;
		wl_list_remove(&ctx->node_destroy.link);
		wl_list_init(&ctx->node_destroy.link);
		// We want to save this ws name to recreate later, hopefully on the
		// same output
		free(ctx->fallback_name);
		ctx->fallback_name = strdup(ws->name);
		if (!ws->output || ws->output->node.destroying) {
			// If the output is being destroyed it would be pointless to track
			// If the output is being disabled, we'll find out if it's still
			// disabled when we try to match it.
			ctx->node = &root->node;
			break;
		}
		ctx->node = &ws->output->node;
		wl_signal_add(&ctx->node->events.destroy, &ctx->node_destroy);
		break;
	case N_OUTPUT:
		wl_list_remove(&ctx->node_destroy.link);
		wl_list_init(&ctx->node_destroy.link);
		// We'll make the ws ctx->name somewhere else
		ctx->node = &root->node;
		break;
	case N_ROOT:
		// Unreachable
		break;
	}
}

static void token_handle_destroy(struct wl_listener *listener, void *data) {
	struct launcher_ctx *ctx = wl_container_of(listener, ctx, token_destroy);
	wl_list_remove(&ctx->token_destroy.link);
	wl_list_init(&ctx->token_destroy.link);
	ctx->token = NULL;
	if (!ctx->activated) {
		launcher_ctx_destroy(ctx);
		return;
	}

	// wlroots destroys a token once it has been used. Add it again while the
	// launch is live, so that every window presenting it belongs to the launch.
	struct wlr_xdg_activation_token_v1 *token =
		wlr_xdg_activation_v1_add_token(server.xdg_activation_v1,
			ctx->token_name);
	if (token == NULL) {
		return;
	}
	ctx->token = token;
	token->data = ctx;
	wl_signal_add(&token->events.destroy, &ctx->token_destroy);
}

struct launcher_ctx *launcher_ctx_create(struct wlr_xdg_activation_token_v1 *token,
		struct sway_node *node) {
	struct launcher_ctx *ctx = calloc(1, sizeof(struct launcher_ctx));

	const char *fallback_name = NULL;
	struct sway_workspace *ws = NULL;
	switch (node->type) {
	case N_CONTAINER:
		// Unimplemented
		free(ctx);
		return NULL;
	case N_WORKSPACE:
		ws = node->sway_workspace;
		fallback_name = ws->name;
		break;
	case N_OUTPUT:;
		struct sway_output *output = node->sway_output;
		ws = output_get_active_workspace(output);
		fallback_name = ws ? ws->name : NULL;
		break;
	case N_ROOT:
		// Unimplemented
		free(ctx);
		return NULL;
	}

	if (!fallback_name) {
		// TODO: implement a better fallback.
		free(ctx);
		return NULL;
	}

	ctx->timer = wl_event_loop_add_timer(server.wl_event_loop,
		ctx_handle_timeout, ctx);
	if (!ctx->timer) {
		free(ctx);
		return NULL;
	}
	wl_event_source_timer_update(ctx->timer, LAUNCHER_CTX_TIMEOUT_MS);
	ctx->created_msec = get_current_time_msec();

	ctx->fallback_name = strdup(fallback_name);
	ctx->token = token;
	ctx->token_name = strdup(wlr_xdg_activation_token_v1_get_name(token));
	ctx->node = node;
	wl_array_init(&ctx->pids);
	wl_list_init(&ctx->views);
	// Having surface set means that the focus check in wlroots has passed
	ctx->had_focused_surface = token->surface != NULL;

	ctx->node_destroy.notify = ctx_handle_node_destroy;
	wl_signal_add(&ctx->node->events.destroy, &ctx->node_destroy);

	ctx->token_destroy.notify = token_handle_destroy;
	wl_signal_add(&token->events.destroy, &ctx->token_destroy);

	wl_list_init(&ctx->link);
	wl_list_insert(&server.pending_launcher_ctxs, &ctx->link);

	token->data = ctx;
	return ctx;
}

static void launch_ctx_handle_seat_destroy(struct wl_listener *listener, void *data) {
	struct launcher_ctx *ctx = wl_container_of(listener, ctx, seat_destroy);
	ctx->seat = NULL;
	wl_list_remove(&ctx->seat_destroy.link);
}

// Creates a context with a new token for the internal launcher
struct launcher_ctx *launcher_ctx_create_internal(void) {
	struct sway_seat *seat = input_manager_current_seat();
	struct sway_workspace *ws = seat_get_focused_workspace(seat);
	if (!ws) {
		sway_log(SWAY_DEBUG, "Failed to create launch context. No workspace.");
		return NULL;
	}

	struct wlr_xdg_activation_token_v1 *token =
		wlr_xdg_activation_token_v1_create(server.xdg_activation_v1);

	struct launcher_ctx *ctx = launcher_ctx_create(token, &ws->node);
	if (!ctx) {
		wlr_xdg_activation_token_v1_destroy(token);
		return NULL;
	}
	ctx->seat = seat;
	ctx->seat_destroy.notify = launch_ctx_handle_seat_destroy;
	wl_signal_add(&seat->wlr_seat->events.destroy, &ctx->seat_destroy);

	return ctx;
}

const char *launcher_ctx_get_token_name(struct launcher_ctx *ctx) {
	return ctx->token_name;
}
