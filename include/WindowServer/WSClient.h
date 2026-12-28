/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * WSClient.h - libWindowServerClient, the C client library for
 * WindowServer. It hides the Mach and socket details of WSProtocol.h.
 *
 * Usage outline:
 *
 *	ws_connection_t *c = ws_connect("TextEdit", 0);
 *	uint32_t win = ws_window_create(c, &frame, WS_LEVEL_NORMAL, 0, "Untitled");
 *	ws_buffer_t *b = ws_buffer_create(c, frame.width, frame.height, 1);
 *	... draw into ws_buffer_data(b) (premultiplied ARGB8888) ...
 *	ws_window_attach(c, win, b);
 *	ws_window_commit(c, win, 0);
 *	ws_window_order(c, win, WS_ORDER_ABOVE, 0);
 *	poll ws_connection_fd(c) for POLLIN, then call ws_dispatch(c, handler, ctx)
 *
 * A connection is not thread-safe; use it from one thread at a time.
 * Calls that wait for the server (ws_connect, ws_snapshot,
 * ws_list_windows) may read events off the socket and keep them in an
 * internal queue. After such a call, run ws_dispatch() even if the fd
 * isn't readable (ws_pending() tells you whether anything is queued).
 *
 * Unless noted, functions return 0 on success and -1 with errno set.
 */
#ifndef _WINDOWSERVER_WSCLIENT_H_
#define _WINDOWSERVER_WSCLIENT_H_

#include <stddef.h>
#include <stdint.h>
#include <WindowServer/WSTypes.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ws_connection ws_connection_t;
typedef struct ws_buffer ws_buffer_t;

typedef void (*ws_event_handler_t)(ws_connection_t *conn,
    const ws_event_t *event, void *context);

/*
 * Connect to WindowServer. The service name comes from the
 * WS_SERVICE_NAME environment variable, or WS_SERVICE_NAME by default.
 * flags: WS_CONNECT_* . Returns NULL with errno set on failure.
 *
 * With WS_CONNECT_XKB the connection also gets WS_EVENT_KEYMAP,
 * WS_EVENT_MODIFIERS and WS_EVENT_KEYS_HELD (WSTypes.h). A keymap event
 * carries a descriptor in u.keymap.fd that the handler must close.
 *
 * With WS_CONNECT_WAIT the call waits for the server however long it
 * takes to start: launchd holds the service's port from boot, the hello
 * queues there, and its reply is awaited with no timeout (loginwindow
 * at boot). It fails with ENOENT if no job declares the service, and
 * with EPIPE if the server dies holding the hello. Without it the hello
 * times out after ten seconds, as every other request does.
 */
ws_connection_t *ws_connect(const char *app_name, uint32_t flags);
ws_connection_t *ws_connect_service(const char *service, const char *app_name,
    uint32_t flags);
void		 ws_disconnect(ws_connection_t *conn);

/*
 * Connect as part of another connection's app (WS_CONNECT_JOIN in
 * WSProtocol.h): WindowServer then activates both together, and they
 * share one key window. app_client_id and app_token are that
 * connection's ws_client_id() and ws_client_token(), handed to this
 * process by the app (XLibre.app passes them to the X server it
 * starts). Fails with EPERM if they're wrong, and with ENOTSUP if the
 * server can't join apps.
 */
ws_connection_t *ws_connect_join(const char *app_name, uint32_t flags,
    uint32_t app_client_id, uint64_t app_token);

/* File descriptor to poll for POLLIN; events are read by ws_dispatch. */
int		 ws_connection_fd(ws_connection_t *conn);
uint32_t	 ws_client_id(ws_connection_t *conn);
/*
 * The connection's secret token. Anyone holding it with the client id
 * can join this connection's app (ws_connect_join), so hand it only to
 * a helper process of your own, never on a command line other users
 * can read.
 */
uint64_t	 ws_client_token(ws_connection_t *conn);
/* Client id of the app this connection belongs to: its own id, or the
 * app it joined. 0 if the server predates joining. */
uint32_t	 ws_app_id(ws_connection_t *conn);
uint32_t	 ws_server_flags(ws_connection_t *conn);
const ws_screen_info_t *ws_main_screen(ws_connection_t *conn);
/*
 * The main screen's usable area (see "The screen and its usable area"
 * in WSProtocol.h): the screen minus the Dock's strip, as of the last
 * event dispatched. Both follow WS_EVENT_SCREEN_CHANGED and
 * WS_EVENT_USABLE_AREA. Servers without WS_SERVER_USABLE_AREA: fills
 * in the whole screen and fails with ENOTSUP.
 */
int		 ws_usable_area(ws_connection_t *conn, ws_rect_t *area);
/*
 * The height of the menu bar strip along the top of the main screen
 * (see "The menu bar strip" in WSProtocol.h), as of the last event
 * dispatched: a Dock on the top edge sits directly below it. 0 when
 * there is none, or from servers without WS_SERVER_MENU_BAR.
 */
uint32_t	 ws_menu_bar_height(ws_connection_t *conn);

/*
 * Read and dispatch all available events without blocking. Returns
 * the number of events dispatched, or -1 when the connection is gone
 * (errno EPIPE) or broken.
 */
int		 ws_dispatch(ws_connection_t *conn, ws_event_handler_t handler,
    void *context);
/* Wait up to timeout_ms (-1 = forever) for one event. Returns 1 with
 * *event filled in, 0 on timeout, -1 on error. */
int		 ws_next_event(ws_connection_t *conn, ws_event_t *event,
    int timeout_ms);
/* Nonzero if events are queued inside the library. */
int		 ws_pending(ws_connection_t *conn);
/* Round trip: returns after the server has handled earlier requests. */
int		 ws_sync(ws_connection_t *conn);

/* Windows. ws_window_create returns the window id, 0 on failure. New
 * windows are ordered out; order them in with ws_window_order. */
uint32_t	 ws_window_create(ws_connection_t *conn, const ws_rect_t *frame,
    int32_t level, uint32_t flags, const char *title);
int		 ws_window_destroy(ws_connection_t *conn, uint32_t window);
int		 ws_window_set_frame(ws_connection_t *conn, uint32_t window,
    const ws_rect_t *frame);
int		 ws_window_set_level(ws_connection_t *conn, uint32_t window,
    int32_t level);
int		 ws_window_order(ws_connection_t *conn, uint32_t window,
    int op, uint32_t relative_to);
int		 ws_window_set_title(ws_connection_t *conn, uint32_t window,
    const char *title);
int		 ws_window_set_flags(ws_connection_t *conn, uint32_t window,
    uint32_t flags);
int		 ws_window_make_key(ws_connection_t *conn, uint32_t window);
/*
 * The smallest and largest frame the window takes (NSWindow's minSize
 * and maxSize), 0 for no limit: window tiling centres a window whose
 * maximum is smaller than its tile, and doesn't let the user shrink a
 * tile below the minimum (a layout may). Servers with WS_SERVER_TILING
 * (others fail with ENOTSUP).
 */
int		 ws_window_set_size_limits(ws_connection_t *conn,
    uint32_t window, uint32_t min_width, uint32_t min_height,
    uint32_t max_width, uint32_t max_height);
/*
 * ws_window_create without the round trip, on servers with
 * WS_SERVER_WINDOW_IDS: the id comes from a block the library reserves
 * (one round trip per 256 windows), and the request goes one-way, so a
 * failure arrives later as WS_EVENT_ERROR about that id. On older
 * servers it is ws_window_create.
 */
uint32_t	 ws_window_create_nowait(ws_connection_t *conn,
    const ws_rect_t *frame, int32_t level, uint32_t flags, const char *title);
/*
 * The part of the window that takes pointer events (servers with
 * WS_SERVER_INPUT_REGION, else ENOTSUP), window-local rectangles: X's
 * input shape. count 0 makes the whole window let the pointer through;
 * rects NULL makes all of it take events again.
 */
int		 ws_window_set_input_region(ws_connection_t *conn,
    uint32_t window, const ws_rect_t *rects, unsigned count);

/*
 * Buffers: a memfd of width*height premultiplied ARGB8888 pixels,
 * mapped into the client and handed to the server once. scale is the
 * number of buffer pixels per point (1 for now).
 */
ws_buffer_t	*ws_buffer_create(ws_connection_t *conn, uint32_t width,
    uint32_t height, uint32_t scale);
/*
 * The same with a pixel format: WS_FORMAT_ARGB8888 (what
 * ws_buffer_create makes) or WS_FORMAT_XRGB8888, whose top byte is
 * ignored: the window is opaque (servers with WS_SERVER_XRGB; older ones
 * answer with a WS_EVENT_ERROR).
 */
ws_buffer_t	*ws_buffer_create_format(ws_connection_t *conn, uint32_t width,
    uint32_t height, uint32_t scale, uint32_t format);
/*
 * GPU buffers (servers with WS_SERVER_DMABUF; "GPU buffers" in
 * WSProtocol.h). ws_dmabuf_formats asks where to allocate and in which
 * formats and modifiers, the fastest first. ws_buffer_create_dmabuf
 * names a single-plane dmabuf the caller allocated (with GBM, say) as a
 * buffer; the fd stays the caller's, and ws_buffer_data is NULL.
 */
typedef struct ws_dmabuf_formats {
	char		render_node[32];
	uint32_t	count;
	struct {
		uint32_t	format;		/* WS_FORMAT_* */
		uint64_t	modifier;
	} formats[WS_MAX_DMABUF_FORMATS];
} ws_dmabuf_formats_t;

int		 ws_dmabuf_formats(ws_connection_t *conn,
    ws_dmabuf_formats_t *out);
ws_buffer_t	*ws_buffer_create_dmabuf(ws_connection_t *conn, uint32_t width,
    uint32_t height, uint32_t scale, uint32_t format, int fd,
    uint32_t offset, uint32_t stride, uint64_t modifier);
void		 ws_buffer_destroy(ws_connection_t *conn, ws_buffer_t *buffer);
void		*ws_buffer_data(ws_buffer_t *buffer);
uint32_t	 ws_buffer_stride(ws_buffer_t *buffer);
uint32_t	 ws_buffer_width(ws_buffer_t *buffer);
uint32_t	 ws_buffer_height(ws_buffer_t *buffer);
uint32_t	 ws_buffer_id(ws_buffer_t *buffer);

/*
 * Attach a buffer (NULL detaches), add damage in window-local
 * coordinates, then commit. A commit with no damage after a new
 * attach repaints the whole window. The previous buffer is handed
 * back with WS_EVENT_BUFFER_RELEASE.
 *
 * Damage says what changed since the previous commit, and the new
 * buffer must hold the whole window as of this commit (a client that
 * double-buffers copies what the other buffer is missing). The server
 * may keep the window's pixels between commits, on a GPU for instance,
 * and update only the damage: pixels left out of it can stay stale.
 */
int		 ws_window_attach(ws_connection_t *conn, uint32_t window,
    ws_buffer_t *buffer);
int		 ws_window_damage(ws_connection_t *conn, uint32_t window,
    const ws_rect_t *rects, unsigned count);
int		 ws_window_commit(ws_connection_t *conn, uint32_t window,
    uint32_t flags);
/*
 * Commit with a new frame, so a resize shows its new size and its new
 * buffer together (servers with WS_SERVER_COMMIT_FRAME; on older ones
 * it sets the frame, then commits).
 */
int		 ws_window_commit_frame(ws_connection_t *conn, uint32_t window,
    uint32_t flags, const ws_rect_t *frame);

/*
 * Minimizing, on servers with WS_SERVER_MINIMIZE (ws_server_flags()).
 * ws_window_minimize() replaces the window with a live tile; the
 * server sends WS_EVENT_WINDOW_RESTORE when the user double-clicks it,
 * and ordering the window in (ws_window_order) restores it.
 * ws_set_app_icon() gives the icon shown on the tiles: width x height
 * premultiplied ARGB8888 pixels, rows `stride` bytes apart, at most
 * WS_MAX_APP_ICON square. NULL removes it. Older servers ignore both,
 * so check for WS_SERVER_MINIMIZE first.
 */
int		 ws_window_minimize(ws_connection_t *conn, uint32_t window);
/*
 * ws_window_minimize_where() also says where the window goes:
 * WS_MINIMIZE_INTO_DOCK (the Dock, or the bottom row while no Dock is
 * connected), WS_MINIMIZE_BOTTOM_ROW, or WS_MINIMIZE_DEFAULT (the
 * server's MinimizeIntoDock, as ws_window_minimize()). On servers
 * without WS_SERVER_MINIMIZE_WHERE it's ws_window_minimize().
 */
int		 ws_window_minimize_where(ws_connection_t *conn, uint32_t window,
    uint32_t where);
int		 ws_set_app_icon(ws_connection_t *conn, uint32_t width,
    uint32_t height, const void *argb, uint32_t stride);

/* Cursor: a standard kind, or WS_CURSOR_CUSTOM with a buffer. */
int		 ws_set_cursor(ws_connection_t *conn, uint32_t kind,
    ws_buffer_t *image, int32_t hot_x, int32_t hot_y);
int		 ws_set_cursor_visible(ws_connection_t *conn, int visible);
/*
 * A cursor for one window, shown over it instead of the connection's
 * (servers with WS_SERVER_WINDOW_CURSOR, else ENOTSUP).
 * WS_CURSOR_INHERIT goes back to the connection's. The server keeps its
 * own reference to the image, so it may be destroyed right after.
 */
int		 ws_window_set_cursor(ws_connection_t *conn, uint32_t window,
    uint32_t kind, ws_buffer_t *image, int32_t hot_x, int32_t hot_y);

/*
 * Pointer grabs (servers with WS_SERVER_POINTER_GRAB, else ENOTSUP; see
 * "Pointer grabs" in WSProtocol.h). ws_pointer_grab waits for the
 * answer: EPERM unless this connection's app is active, EBUSY if
 * another connection holds the grab. mode WS_GRAB_POINTER sends every
 * pointer event here (hdr.window 0 over anything that isn't one of
 * this connection's windows) and activates nothing; WS_GRAB_OUTSIDE
 * only sends WS_EVENT_POINTER_OUTSIDE for the first press outside its
 * windows, and ends there. The server ends a grab itself with
 * WS_EVENT_POINTER_UNGRABBED when the app is deactivated or the
 * overview opens.
 */
int		 ws_pointer_grab(ws_connection_t *conn, uint32_t mode);
int		 ws_pointer_ungrab(ws_connection_t *conn);
/*
 * Pointer warp and query (servers with WS_SERVER_POINTER_WARP, else
 * ENOTSUP; see "Pointer warp and query" in WSProtocol.h).
 *   ws_warp_pointer	move the pointer to x, y, local to `window` (one
 *			of this connection's) or the screen's (window 0);
 *			only while this app is active and the pointer is
 *			over one of its windows, or this connection holds
 *			the grab (else WS_EVENT_ERROR, EPERM)
 *   ws_query_pointer	where the pointer is; for the active app, or
 *			while the pointer is over one of this
 *			connection's windows (EPERM otherwise)
 *   ws_pointer_track	while this app is active, also get
 *			WS_EVENT_MOUSE_MOVED with hdr.window 0 over
 *			anything that isn't one of its windows
 */
int		 ws_warp_pointer(ws_connection_t *conn, uint32_t window,
    double x, double y);
int		 ws_query_pointer(ws_connection_t *conn, ws_pointer_info_t *info);
int		 ws_pointer_track(ws_connection_t *conn, int on);

/* Activation: make this app the active app, or give it up.
 * ws_activate_flags takes WS_ACTIVATE_* (WS_ACTIVATE_RAISE: servers with
 * WS_SERVER_ACTIVATE_RAISE; older ones just activate). */
int		 ws_activate(ws_connection_t *conn);
int		 ws_activate_flags(ws_connection_t *conn, uint32_t flags);
int		 ws_deactivate(ws_connection_t *conn);

/*
 * The Mac menu style: this app's menu bar along the top of the screen
 * is `height` pixels, 0 when it shows none. The active app's sets the
 * menu bar strip that comes off the usable area (see "The menu bar
 * strip" in WSProtocol.h). Servers with WS_SERVER_MENU_BAR.
 */
int		 ws_set_menu_bar(ws_connection_t *conn, uint32_t height);

/*
 * The Mac menu style on servers with WS_SERVER_STATUS_ITEMS (else
 * ENOTSUP): as ws_set_menu_bar, and `window` is this app's menu bar.
 * WindowServer puts it on WS_LEVEL_MENU_BAR along the main display's
 * top, and shows it while this app is active, swapping it with the
 * outgoing app's bar in one frame (see "The menu bar" in WSProtocol.h).
 * height 0 ends it.
 */
int		 ws_set_menu_bar_window(ws_connection_t *conn, uint32_t window,
		    uint32_t height);

/*
 * Make `window` a status item `width` points wide at the right end of
 * the menu bar, or with width 0 an ordinary window again. Larger
 * priorities go further right (WS_STATUS_PRIORITY_*). WindowServer
 * places it (WS_EVENT_WINDOW_FRAME); it shows while it's ordered in and
 * there is a menu bar strip. Servers with WS_SERVER_STATUS_ITEMS, else
 * ENOTSUP.
 */
int		 ws_status_item(ws_connection_t *conn, uint32_t window,
		    uint32_t width, int32_t priority);

/*
 * How far the status items reach in from the right end of the menu
 * bar, in points, as of the last event dispatched (0 for none, or from
 * older servers): an app's menu bar stops its menus short of it.
 */
uint32_t	 ws_status_items_width(ws_connection_t *conn);

/*
 * Drag and drop (servers with WS_SERVER_DRAG, else ENOTSUP; see "Drag
 * and drop" in WSProtocol.h). Put the data on the pasteboard first,
 * then hand the drag to WindowServer with ws_drag_begin while the
 * button that went down in one of this app's windows is held. It
 * answers with the session id, or fails with EPERM (not this app's
 * button), EBUSY (another drag), EINVAL (image too large, types too
 * long). WindowServer then moves the image, sends WS_EVENT_DRAG to the
 * windows it passes over and WS_EVENT_DRAG_STATUS here, and ends with
 * WS_EVENT_DRAG_END.
 *
 *   ws_drag_status	a window that got WS_EVENT_DRAG ENTER or UPDATE
 *			says which operation it would take (WS_DRAG_OP_*,
 *			WS_DRAG_OP_NONE for none); flags WS_DRAG_STATUS_*
 *   ws_drag_cancel	the source gives the drag up
 *   ws_drag_query	tools: the drag under way, if any
 */
typedef struct ws_drag_params {
	uint32_t	window;		/* the window the drag starts in, or 0 */
	ws_buffer_t	*image;		/* drag image, NULL for none; may be
					   destroyed once ws_drag_begin returns */
	int32_t		hot_x;		/* the pointer's position in the image */
	int32_t		hot_y;
	uint32_t	ops_local;	/* WS_DRAG_OP_* onto this app's windows */
	uint32_t	ops_external;	/* onto other apps' */
	uint32_t	flags;		/* WS_DRAG_SLIDE_BACK,
					   WS_DRAG_IGNORE_MODIFIERS */
	int32_t		slide_x;	/* where the image's top-left corner */
	int32_t		slide_y;	/* slides back to (screen) */
	const char	*pasteboard;	/* the pasteboard with the data */
	const char *const *types;	/* the types on it */
	unsigned	ntypes;
} ws_drag_params_t;

int		 ws_drag_begin(ws_connection_t *conn,
    const ws_drag_params_t *params, uint32_t *session);
int		 ws_drag_status(ws_connection_t *conn, uint32_t session,
    uint32_t window, uint32_t operation, uint32_t flags);
int		 ws_drag_cancel(ws_connection_t *conn, uint32_t session);
int		 ws_drag_query(ws_connection_t *conn, ws_event_drag_state_t *state);

/*
 * Tool requests (wsctl). ws_snapshot returns the composited screen
 * as a mapped image; release it with ws_snapshot_free.
 */
typedef struct ws_snapshot {
	uint32_t	width;
	uint32_t	height;
	uint32_t	stride;
	uint32_t	format;		/* WS_FORMAT_XRGB8888 */
	void		*pixels;
	size_t		map_size;
} ws_snapshot_t;

int		 ws_snapshot(ws_connection_t *conn, ws_snapshot_t *out);
/* One display's panel (WS_SERVER_DISPLAYS; 0: the main display's).
   Older servers send the main display's whatever the id. */
int		 ws_snapshot_display(ws_connection_t *conn, uint32_t display,
    ws_snapshot_t *out);
void		 ws_snapshot_free(ws_snapshot_t *snap);
/*
 * Screen capture (servers with WS_SERVER_CAPTURE, else ENOTSUP; see
 * "Screen capture" in WSProtocol.h). Nothing comes until the user has
 * allowed the app (root and an app's own windows are exempt).
 *
 * ws_capture_start asks for a stream of the screen (window 0) or of a
 * window, and returns its id (0 on failure, errno set). flags:
 * WS_CAPTURE_CURSOR, WS_CAPTURE_ONESHOT; width and height: the output
 * size, 0 for the source's; max_fps: 0 for no limit. *reply_flags (may
 * be NULL) gets WS_CAPTURE_ASKING, _NO_AGENT or _EXEMPT. When the
 * server has no consent agent to ask, the library starts one (see
 * WSProtocol.h). ws_capture_start_for is the same for a helper that
 * captures for another program (an X server for an X client): pid and
 * name are that program's.
 *
 * Then ws_dispatch hands over WS_EVENT_CAPTURE_STATE, _BUFFER and
 * _FRAME. The library maps each buffer itself (u.capture_buffer.fd is
 * -1 by then); ws_capture_frame_data gives a frame's pixels (XRGB8888)
 * and stride. Keep a frame as long as needed, then ws_capture_release
 * it: the server only fills buffers it has back. A buffer's mapping
 * stays valid until it's released, even after the stream ended or
 * the size changed.
 *
 * ws_capture_image takes one picture (WS_CAPTURE_ONESHOT): it waits up
 * to timeout_ms (-1: WS_CAPTURE_CONSENT_TIMEOUT seconds) for the user
 * to answer, then for the frame. EPERM: refused; ETIMEDOUT: no answer.
 * Free the picture with ws_snapshot_free.
 *
 * The consent agent connects with WS_CONNECT_CONSENT, gets
 * WS_EVENT_CAPTURE_CONSENT and answers with ws_capture_consent
 * (WS_CONSENT_ALLOW or _DENY). Tools and the agent list the streams
 * with ws_capture_list and stop them or revoke an app's permission
 * with ws_capture_revoke (stream, or key with WS_CAPTURE_REVOKE_*).
 */
uint32_t	 ws_capture_start(ws_connection_t *conn, uint32_t window,
    uint32_t flags, uint32_t width, uint32_t height, uint32_t max_fps,
    uint32_t *reply_flags);
uint32_t	 ws_capture_start_for(ws_connection_t *conn, uint32_t window,
    uint32_t flags, uint32_t width, uint32_t height, uint32_t max_fps,
    int32_t pid, const char *name, uint32_t *reply_flags);
int		 ws_capture_stop(ws_connection_t *conn, uint32_t stream);
const void	*ws_capture_frame_data(ws_connection_t *conn,
    const ws_event_capture_frame_t *frame, uint32_t *stride);
int		 ws_capture_release(ws_connection_t *conn,
    const ws_event_capture_frame_t *frame);
int		 ws_capture_image(ws_connection_t *conn, uint32_t window,
    uint32_t flags, int timeout_ms, ws_snapshot_t *out);
int		 ws_capture_consent(ws_connection_t *conn, uint32_t request,
    uint32_t decision);
int		 ws_capture_list(ws_connection_t *conn,
    void (*fn)(const ws_event_capture_info_t *, void *), void *ctx);
int		 ws_capture_revoke(ws_connection_t *conn, uint32_t stream,
    uint32_t flags, const char *key);
/*
 * Calls fn once per window, bottom to top, then returns. Only
 * WS_CONNECT_CONTROL and WS_CONNECT_DOCK connections may list (EPERM
 * otherwise). ws_list_windows_flags takes WS_LIST_* options
 * (WS_LIST_ORDERED_OUT: windows that aren't shown too).
 */
int		 ws_list_windows(ws_connection_t *conn,
    void (*fn)(const ws_event_window_info_t *info, void *ctx), void *ctx);
int		 ws_list_windows_flags(ws_connection_t *conn, uint32_t options,
    void (*fn)(const ws_event_window_info_t *info, void *ctx), void *ctx);
int		 ws_inject_motion(ws_connection_t *conn, double x, double y);
int		 ws_inject_button(ws_connection_t *conn, uint32_t button,
    int pressed);
int		 ws_inject_key(ws_connection_t *conn, const char *key_name,
    int pressed);
int		 ws_inject_key_tap(ws_connection_t *conn, const char *key_name);
int		 ws_inject_scroll(ws_connection_t *conn, double dx, double dy);
/*
 * Touchpad input, on servers with WS_SERVER_SCROLL_PHASES: a
 * two-finger scroll by dx, dy pixels (0, 0: the fingers lift, which
 * may start momentum scrolling), and fingers resting on the touchpad
 * (libinput's hold gesture), which stops it.
 */
int		 ws_inject_scroll_finger(ws_connection_t *conn, double dx,
    double dy);
int		 ws_inject_hold(ws_connection_t *conn, int down);
/* A touchpad swipe step (WS_GESTURE_*), on servers with WS_SERVER_OVERVIEW. */
int		 ws_inject_swipe(ws_connection_t *conn, uint32_t fingers,
    int phase, double dx, double dy);
/* Headless servers with WS_SERVER_SCREEN_CHANGES: the screen becomes
 * width x height, as a mode change would make it (tests). */
int		 ws_inject_screen_size(ws_connection_t *conn, uint32_t width,
    uint32_t height);
/* Headless servers with WS_SERVER_DISPLAYS (tests): plug in a display of
   width x height pixels (mm: its size, 0 for none; edid_id NULL for a
   made-up one), unplug one, close or open the lid. */
int		 ws_inject_display(ws_connection_t *conn, uint32_t width,
    uint32_t height, uint32_t mm_width, uint32_t mm_height,
    const char *edid_id);
int		 ws_inject_display_unplug(ws_connection_t *conn,
    uint32_t display_id);
int		 ws_inject_lid(ws_connection_t *conn, int closed);

/*
 * The window overview (servers with WS_SERVER_OVERVIEW; tool and Dock
 * connections only). request is WS_OVERVIEW_ALL or _APP (open), _CLOSE
 * or _QUERY; then *state (if not NULL) gets the state and fn is called
 * for each window shown.
 */
int		 ws_overview(ws_connection_t *conn, uint32_t request,
    ws_event_overview_t *state,
    void (*fn)(const ws_event_overview_item_t *item, void *ctx), void *ctx);

/*
 * Window tiling (servers with WS_SERVER_TILING; tool and Dock
 * connections only; see "Window tiling" in WSProtocol.h). op is
 * WS_TILING_QUERY, _FOCUS or _SWAP (arg WS_TILING_DIR_*), _RESIZE (arg
 * > 0 grows, < 0 shrinks the focused tile) or _FLOAT (window, 0 for the
 * key window; arg 1 float, 0 tile again, 2 toggle); then *state (if not
 * NULL) gets the state and fn is called for each tiled window, in layout
 * order, and each window the user floated or that didn't fit. Turning
 * tiling on and off and the layout are settings (WindowMode,
 * TilingLayout...: ws_set_setting).
 */
int		 ws_tiling(ws_connection_t *conn, uint32_t op, uint32_t window,
    int32_t arg, ws_event_tiling_t *state,
    void (*fn)(const ws_event_tiling_item_t *item, void *ctx), void *ctx);

/*
 * The Dock (WS_CONNECT_DOCK on servers with WS_SERVER_DOCK; see "The
 * Dock" in WSProtocol.h). A Dock connection lists every app's windows
 * (ws_list_windows_flags), gets WS_EVENT_WINDOW_LIST_CHANGED when that
 * list changes and WS_EVENT_DOCK_STATE, and may:
 *   ws_dock_activate	activate app `app_id` (window 0), or the app of
 *			`window` with that window key and in front; a
 *			minimized window is restored instead
 *   ws_dock_restore	ask the owner of a minimized window to restore it
 *   ws_dock_preview	a scaled picture of a window, at most max_size
 *			pixels on its longer side, premultiplied
 *			ARGB8888; release it with ws_snapshot_free
 *   ws_dock_show_minimized
 *			say this Dock can show minimized windows;
 *			WindowServer then hands it the ones minimized into
 *			the Dock (WS_DOCK_MINIMIZED_WINDOWS) instead of
 *			drawing tiles for them
 *   ws_dock_set_start_menu
 *			say this Dock shows a Start menu: a tap of the
 *			Start (Command) key on its own then comes to it as
 *			WS_EVENT_START_KEY
 *   ws_dock_set_screenshot_keys
 *			say this Dock takes the screenshot keys (Command+
 *			Shift+3, 4, 5 and Print Screen): they then come to
 *			it as WS_EVENT_SCREENSHOT_KEY, from every app
 *   ws_dock_set_edge	say which screen edge this Dock is on
 *			(WS_DOCK_EDGE_*) and how thick it is, so tiling
 *			keeps it free; servers with WS_SERVER_DOCK_EDGE
 */
int		 ws_dock_activate(ws_connection_t *conn, uint32_t app_id,
    uint32_t window);
int		 ws_dock_restore(ws_connection_t *conn, uint32_t window);
int		 ws_dock_show_minimized(ws_connection_t *conn, int on);
int		 ws_dock_set_start_menu(ws_connection_t *conn, int on);
int		 ws_dock_set_screenshot_keys(ws_connection_t *conn, int on);
int		 ws_dock_set_edge(ws_connection_t *conn, uint32_t edge,
    uint32_t thickness);
int		 ws_dock_preview(ws_connection_t *conn, uint32_t window,
    uint32_t max_size, ws_snapshot_t *out);

/*
 * Settings, on servers with WS_SERVER_SETTINGS (others fail with
 * ENOTSUP); see "Settings" in WSProtocol.h. Changing them is for the
 * console user (EPERM otherwise).
 *
 *   ws_set_settings	change the session's values: count entries of
 *			key, WS_SETTING_* type and value as text (a string
 *			is parsed for any key; WS_SETTING_DEFAULT drops
 *			the session's value). flags: WS_SETTINGS_*. If a
 *			key is refused, failed_key (may be NULL) gets its
 *			name; with WS_SETTINGS_SKIP_INVALID the call
 *			succeeds and failed_key names the first key left
 *			out ("" if none). Long lists go in several
 *			requests.
 *   ws_set_setting	one key
 *   ws_get_settings	fn gets every key's value in effect
 *   ws_settings_load_file
 *			send a flat plist of settings (a user's
 *			org.nextbsd.WindowServer defaults) as one set:
 *			flags WS_SETTINGS_REPLACE | WS_SETTINGS_SKIP_INVALID
 *			is what a login does. A missing file is an
 *			empty set.
 *   ws_user_settings_path
 *			that file for this user: $HOME/Library/Preferences/
 *			org.nextbsd.WindowServer.plist (the directory
 *			follows GNUSTEP_USER_DEFAULTS_DIR when it's set)
 *   ws_set_keyboard_layout
 *			make layout `index` of the KeyboardLayout list
 *			active (EINVAL past its end)
 *   ws_list_keyboard_layouts
 *			fn gets each layout in the list
 *			(WS_KEYBOARD_LAYOUT_ACTIVE marks the active one).
 *			Tool and Dock connections also get a
 *			WS_EVENT_KEYBOARD_LAYOUT with
 *			WS_KEYBOARD_LAYOUT_CHANGED whenever the active
 *			layout changes, and WS_EVENT_SETTINGS_CHANGED
 *			when settings do.
 *   ws_list_input_devices
 *			fn gets each input device (WS_INPUT_TOUCHPAD,
 *			WS_INPUT_MOUSE...)
 */
#define WS_SETTINGS_DOMAIN	"org.nextbsd.WindowServer"

typedef struct ws_setting {
	const char	*key;
	int		type;		/* WS_SETTING_* */
	const char	*value;
} ws_setting_t;

int		 ws_set_settings(ws_connection_t *conn, uint32_t flags,
    const ws_setting_t *settings, unsigned count, char *failed_key,
    size_t failed_len);
int		 ws_set_setting(ws_connection_t *conn, const char *key, int type,
    const char *value);
int		 ws_get_settings(ws_connection_t *conn,
    void (*fn)(const ws_event_setting_t *setting, void *ctx), void *ctx);
int		 ws_settings_load_file(ws_connection_t *conn, const char *path,
    uint32_t flags, char *failed_key, size_t failed_len);
int		 ws_user_settings_path(char *buf, size_t len);
int		 ws_set_keyboard_layout(ws_connection_t *conn, uint32_t index);

/*
 * The screen for the text console (WS_MSG_CONSOLE, "Giving the screen to
 * the console" in WSProtocol.h): root's WS_CONNECT_CONTROL connections
 * only. ws_console_release() gives the screen to the kernel console
 * until ws_console_acquire(), or until this connection goes away.
 */
int		 ws_console_release(ws_connection_t *conn);
int		 ws_console_acquire(ws_connection_t *conn);
int		 ws_list_keyboard_layouts(ws_connection_t *conn,
    void (*fn)(const ws_event_keyboard_layout_t *layout, void *ctx),
    void *ctx);
int		 ws_list_input_devices(ws_connection_t *conn,
    void (*fn)(const ws_event_input_device_t *device, void *ctx), void *ctx);

/*
 * Displays (servers with WS_SERVER_DISPLAYS, "Displays" in WSProtocol.h;
 * ENOTSUP from others).
 *   ws_list_displays	fn gets each display, the main one first
 *   ws_list_display_modes
 *			fn gets display_id's "looks like" sizes, then its
 *			modes (WS_DISPLAY_MODE_*)
 *   ws_display_set_looks_like, _set_mode, _set_origin, _set_main,
 *   ws_display_set_mirror
 *			one change; flags WS_DISPLAY_CONFIRM makes it go
 *			back by itself unless ws_display_keep() follows
 *			within WS_DISPLAY_REVERT_MS
 *   ws_display_keep, ws_display_revert
 *			keep or undo the pending change
 * Every connection gets WS_EVENT_DISPLAYS_CHANGED when the displays
 * change; list them again then.
 */
int		 ws_list_displays(ws_connection_t *conn,
    void (*fn)(const ws_display_info_t *display, void *ctx), void *ctx);
int		 ws_list_display_modes(ws_connection_t *conn, uint32_t display_id,
    void (*fn)(const ws_display_mode_t *mode, void *ctx), void *ctx);
int		 ws_display_set_looks_like(ws_connection_t *conn,
    uint32_t display_id, uint32_t width, uint32_t height, uint32_t flags);
int		 ws_display_set_mode(ws_connection_t *conn, uint32_t display_id,
    uint32_t width, uint32_t height, uint32_t refresh_mhz, uint32_t flags);
int		 ws_display_set_origin(ws_connection_t *conn, uint32_t display_id,
    int32_t x, int32_t y, uint32_t flags);
int		 ws_display_set_main(ws_connection_t *conn, uint32_t display_id,
    uint32_t flags);
int		 ws_display_set_mirror(ws_connection_t *conn, uint32_t display_id,
    uint32_t of, uint32_t flags);
int		 ws_display_keep(ws_connection_t *conn);
int		 ws_display_revert(ws_connection_t *conn);

/* Names for event types and helpers, for logging. */
const char	*ws_event_name(uint16_t type);

#ifdef __cplusplus
}
#endif

#endif /* !_WINDOWSERVER_WSCLIENT_H_ */
