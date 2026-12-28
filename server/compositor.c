/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The compositor. Windows are composited bottom to top, but only inside
 * the damaged region, by the renderer (srv->renderer: render_pixman.c
 * today). Windows hidden there under opaque windows are left out, and
 * the background is only filled where no opaque window is. The output
 * backend then puts the same region on the screen (DRM) or does nothing
 * (headless).
 *
 * HiDPI and displays (display.c): positions are points of the whole
 * desktop, the backing store is scale pixels per point. Images are drawn
 * at their own pixels per point (shadow_image); one of another scale is
 * scaled. Each display shows its part of the backing store; where that
 * isn't its panel's size, the renderer scales the damaged part to the
 * panel at the end of the frame.
 *
 * The first frame (E93, nextbsd/nextbsd#1073): the boot splash stays on
 * the screen until there is a real frame to replace it, as on Darwin,
 * where the booter's picture stays until WindowServer has one. Nothing
 * is presented, so the output sets no mode and shows no cursor, until
 * the first repaint in which client windows cover every display with
 * opaque pixels: the desktop (Workspace's background) or loginwindow's
 * login screen. That frame goes to the screen in one modeset, straight
 * from the splash, and no part of it is the server's own background,
 * which is black. A key press or a click first shows the screen as it
 * is, for a session with nothing that covers it. Headless servers have
 * no splash and present from the start.
 */

#include <sys/mman.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "server.h"

static void draw_cursor(struct ws_server *srv);

static void repaint_region(struct ws_server *srv, pixman_region32_t *region,
    pixman_region32_t *out);

/*
 * The renderer for the current sizes; a GPU one that can't falls back
 * to pixman. While running, the GPU renderer's buffer is on screen: so
 * its flip finishes first, pixman draws a whole frame and the output
 * shows it, and only then does the GPU renderer let its buffers go
 * (removing the framebuffer on screen would turn the display off).
 */
static int
renderer_init(struct ws_server *srv)
{
	const struct ws_renderer_ops *old;
	pixman_region32_t all, out;
	bool shown;

	if (srv->renderer == NULL)
		srv->renderer = &pixman_renderer_ops;
	if (srv->renderer->init(srv) == 0)
		return 0;
	if (srv->renderer == &pixman_renderer_ops)
		return -1;
	old = srv->renderer;
	shown = old->scanout != NULL && srv->display_active &&
	    srv->output->take_screen != NULL;
	if (shown && srv->present_pending && srv->output->wait_present != NULL)
		srv->output->wait_present(srv);
	srv->renderer = &pixman_renderer_ops;
	if (srv->renderer->init(srv) < 0) {
		old->fini(srv);
		return -1;
	}
	if (shown) {
		pixman_region32_init_rect(&all, 0, 0, srv->width,
		    srv->height);
		repaint_region(srv, &all, &out);
		pixman_region32_fini(&out);
		pixman_region32_fini(&all);
		srv->output->take_screen(srv);
	}
	old->fini(srv);
	return 0;
}

int
compositor_init(struct ws_server *srv)
{
	if (renderer_init(srv) < 0)
		return -1;
	ws_info("renderer: %s", srv->renderer->name);
	pixman_region32_init(&srv->damage);
	damage_all(srv);
	return 0;
}

/* The points, scale or panel changed (display.c): new images, all
   damaged. */
int
compositor_resize(struct ws_server *srv)
{
	if (renderer_init(srv) < 0)
		return -1;
	pixman_region32_clear(&srv->damage);
	damage_all(srv);
	return 0;
}

/* ---- drawing in points ---- */

/* The main display's panel pixel for a point (captures). */
double
panel_x(struct ws_server *srv, double x)
{
	struct ws_display *d = srv->main;

	if (d == NULL || d->frame.width <= 0)
		return x;
	return d->dest.x + (x - d->frame.x) * d->dest.width / d->frame.width;
}

double
panel_y(struct ws_server *srv, double y)
{
	struct ws_display *d = srv->main;

	if (d == NULL || d->frame.height <= 0)
		return y;
	return d->dest.y + (y - d->frame.y) * d->dest.height /
	    d->frame.height;
}

/*
 * Draw w x h points of src, an image with src_scale pixels per point,
 * with its top-left corner at x, y. Another scale than the screen's is
 * scaled: up by whole steps pixel for pixel (a 1x X window stays
 * crisp, only bigger), otherwise bilinear.
 */
static void
draw_image(struct ws_server *srv, struct ws_window *win, bool blend,
    pixman_image_t *src, uint32_t src_scale, double opacity, int32_t x,
    int32_t y, int32_t w, int32_t h)
{
	int32_t s = (int32_t)srv->scale;
	struct ws_draw d = { .src = src, .window = win, .x = x * s,
	    .y = y * s, .w = w * s, .h = h * s, .fx = 1.0, .fy = 1.0,
	    .blend = blend, .opacity = opacity };

	if (w <= 0 || h <= 0)
		return;
	if (src_scale == 0)
		src_scale = 1;
	if ((int32_t)src_scale != s) {
		d.fx = d.fy = (double)src_scale / s;
		d.smooth = s % (int32_t)src_scale != 0;
	}
	srv->renderer->draw(srv, &d);
}

void
shadow_image(struct ws_server *srv, bool blend, pixman_image_t *src,
    uint32_t src_scale, double opacity, int32_t x, int32_t y, int32_t w,
    int32_t h)
{
	draw_image(srv, NULL, blend, src, src_scale, opacity, x, y, w, h);
}

/* Draw sw x sh pixels of src into r (points), bilinear, with an
   opacity. */
void
shadow_scaled(struct ws_server *srv, pixman_image_t *src, int sw, int sh,
    ws_rect_t r, double opacity)
{
	int32_t s = (int32_t)srv->scale;
	struct ws_draw d = { .src = src, .x = r.x * s, .y = r.y * s,
	    .w = r.width * s, .h = r.height * s, .smooth = true, .pad = true,
	    .blend = true, .opacity = opacity };

	if (r.width <= 0 || r.height <= 0 || sw <= 0 || sh <= 0)
		return;
	d.fx = (double)sw / (r.width * s);
	d.fy = (double)sh / (r.height * s);
	srv->renderer->draw(srv, &d);
}

/*
 * Menus are frosted glass (nextbsd/nextbsd#708): a see-through window at
 * a menu level, a NeXT main menu, a submenu or torn-off menu, a pop-up
 * list, has what is under it blurred before it is drawn over it, as on a
 * Mac, so a translucent menu stays readable over anything. The blur
 * reads WS_BLUR_RADIUS points around each spot.
 */
#define WS_BLUR_RADIUS	24

static bool
window_blurs(struct ws_server *srv, struct ws_window *w)
{
	if (srv->renderer->blur == NULL || !w->visible || w->minimized ||
	    w->tile_for != NULL || w->buffer == NULL || menubar_managed(w))
		return false;
	if (w->level != WS_LEVEL_MAIN_MENU && w->level != WS_LEVEL_SUBMENU &&
	    w->level != WS_LEVEL_POPUP_MENU)
		return false;
	return (w->flags & WS_WINDOW_OPAQUE) == 0 &&
	    w->buffer->format != WS_FORMAT_XRGB8888;
}

/* Blur what is under w, where w is drawn, before w is drawn. */
static void
blur_under(struct ws_server *srv, struct ws_window *w)
{
	struct ws_buffer *b = w->buffer;
	int32_t s = (int32_t)srv->scale;
	int32_t bw = (int32_t)(b->width / b->scale);
	int32_t bh = (int32_t)(b->height / b->scale);
	struct ws_draw d = { .src = b->image, .window = w,
	    .x = w->frame.x * s, .y = w->frame.y * s, .fx = 1.0, .fy = 1.0,
	    .blend = true, .opacity = 1.0 };

	if (bw > w->frame.width)
		bw = w->frame.width;
	if (bh > w->frame.height)
		bh = w->frame.height;
	d.w = bw * s;
	d.h = bh * s;
	if (d.w <= 0 || d.h <= 0 || b->image == NULL)
		return;
	if ((int32_t)b->scale != s) {
		d.fx = d.fy = (double)b->scale / s;
		d.smooth = s % (int32_t)b->scale != 0;
	}
	srv->renderer->blur(srv, &d, WS_BLUR_RADIUS * s);
}

/*
 * A blur reads what is under all of its window and a radius around it,
 * so where a frame's damage meets one, the frame redraws all of that:
 * blurring a part that wasn't drawn again would blur the last blur.
 */
static void
blur_damage(struct ws_server *srv, pixman_region32_t *region)
{
	struct ws_window *w;
	int32_t r = WS_BLUR_RADIUS;
	bool grew;

	do {
		grew = false;
		for (w = srv->stack_bottom; w != NULL; w = w->above) {
			pixman_box32_t f = { w->frame.x - r, w->frame.y - r,
			    w->frame.x + w->frame.width + r,
			    w->frame.y + w->frame.height + r };

			if (!window_blurs(srv, w) ||
			    pixman_region32_contains_rectangle(region, &f) ==
			    PIXMAN_REGION_OUT ||
			    pixman_region32_contains_rectangle(region, &f) ==
			    PIXMAN_REGION_IN)
				continue;
			pixman_region32_union_rect(region, region, f.x1, f.y1,
			    (unsigned)(f.x2 - f.x1), (unsigned)(f.y2 - f.y1));
			grew = true;
		}
	} while (grew);
	pixman_region32_intersect_rect(region, region, 0, 0, srv->width,
	    srv->height);
}

/* Fill w x h points at x, y with a colour (OVER). */
void
shadow_fill(struct ws_server *srv, const pixman_color_t *color, int32_t x,
    int32_t y, int32_t w, int32_t h)
{
	int32_t s = (int32_t)srv->scale;
	pixman_box32_t b = { x * s, y * s, (x + w) * s, (y + h) * s };

	if (w <= 0 || h <= 0)
		return;
	srv->renderer->fill(srv, color, &b, 1);
}

/* Fill boxes in backing pixels with a colour. */
void
shadow_fill_boxes(struct ws_server *srv, const pixman_color_t *color,
    const pixman_box32_t *boxes, int n)
{
	srv->renderer->fill(srv, color, boxes, n);
}

/* A region in points as backing pixels. */
static void
region_to_back(struct ws_server *srv, pixman_region32_t *in,
    pixman_region32_t *out)
{
	int32_t s = (int32_t)srv->scale;
	pixman_box32_t *b;
	int i, n;

	pixman_region32_init(out);
	b = pixman_region32_rectangles(in, &n);
	for (i = 0; i < n; i++)
		pixman_region32_union_rect(out, out, b[i].x1 * s, b[i].y1 * s,
		    (unsigned)((b[i].x2 - b[i].x1) * s),
		    (unsigned)((b[i].y2 - b[i].y1) * s));
}

void
compositor_fini(struct ws_server *srv)
{
	pixman_region32_fini(&srv->damage);
	if (srv->renderer != NULL)
		srv->renderer->fini(srv);
}

/* The software cursor, at the pointer's backing pixel. */
static void
draw_cursor(struct ws_server *srv)
{
	int32_t s = (int32_t)srv->scale;
	uint32_t is = srv->cursor_image_scale ? srv->cursor_image_scale : 1;
	struct ws_draw d = { .src = srv->cursor_image,
	    .x = (int32_t)floor(srv->ptr_x * s) - srv->cursor_hot_x * s,
	    .y = (int32_t)floor(srv->ptr_y * s) - srv->cursor_hot_y * s,
	    .w = pixman_image_get_width(srv->cursor_image),
	    .h = pixman_image_get_height(srv->cursor_image),
	    .fx = 1.0, .fy = 1.0, .blend = true, .opacity = 1.0 };

	if ((int32_t)is != s) {
		d.fx = d.fy = (double)is / s;
		d.smooth = s % (int32_t)is != 0;
		d.w = d.w * s / (int32_t)is;
		d.h = d.h * s / (int32_t)is;
	}
	srv->renderer->draw(srv, &d);
}

static void
send_frame_done(struct ws_server *srv, struct ws_window *w)
{
	ws_event_t ev;

	event_init(srv, &ev, WS_EVENT_FRAME_DONE, 0, w->id);
	client_send(srv, w->owner, &ev, -1);
}

/* The frame is on screen: answer WS_COMMIT_FRAME_DONE requests. */
void
compositor_present_done(struct ws_server *srv)
{
	struct ws_window *w;

	srv->present_pending = false;
	srv->presented_usec = ws_now_usec();
	for (w = srv->windows; w != NULL; w = w->next) {
		if (w->frame_inflight) {
			w->frame_inflight = false;
			send_frame_done(srv, w);
		}
	}
}

/*
 * Draw window w (or a minimized window's tile) at its place, where it
 * meets ext, with the given opacity (the overview fades windows).
 */
void
composite_window(struct ws_server *srv, struct ws_window *w,
    const pixman_box32_t *ext, double opacity)
{
	struct ws_buffer *b = w->buffer;
	int bw, bh;

	if (opacity <= 0.0)
		return;
	if (w->tile_for != NULL) {
		/* a minimized window's tile (tile.c) */
		if (w->tile_image != NULL)
			shadow_image(srv, true, w->tile_image, srv->scale,
			    opacity, w->frame.x, w->frame.y, w->frame.width,
			    w->frame.height);
		return;
	}
	if (b == NULL || w->frame.width <= 0 || w->frame.height <= 0 ||
	    (b->image == NULL && srv->renderer->buffer_import == NULL))
		return;	/* a GPU buffer, and a renderer that can't */
	bw = (int)(b->width / b->scale);
	bh = (int)(b->height / b->scale);
	if (bw > w->frame.width)
		bw = w->frame.width;
	if (bh > w->frame.height)
		bh = w->frame.height;
	if (w->frame.x >= ext->x2 || w->frame.y >= ext->y2 ||
	    w->frame.x + bw <= ext->x1 || w->frame.y + bh <= ext->y1)
		return;
	draw_image(srv, w, opacity < 1.0 || ((w->flags & WS_WINDOW_OPAQUE) == 0 &&
	    b->format != WS_FORMAT_XRGB8888), b->image, b->scale, opacity,
	    w->frame.x, w->frame.y, bw, bh);
}

/*
 * Draw w's buffer again with its top-left corner at x, y (points), at
 * most maxw x maxh points of it, with an opacity: the menu bar's dimmed
 * copies on the displays without focus (menubar.c). The renderer
 * clips to the frame's region as for any draw.
 */
void
composite_window_copy(struct ws_server *srv, struct ws_window *w, int32_t x,
    int32_t y, int32_t maxw, int32_t maxh, double opacity)
{
	struct ws_buffer *b = w->buffer;
	int32_t bw, bh;

	if (b == NULL || opacity <= 0.0 || w->frame.width <= 0 ||
	    w->frame.height <= 0 ||
	    (b->image == NULL && srv->renderer->buffer_import == NULL))
		return;
	bw = (int32_t)(b->width / b->scale);
	bh = (int32_t)(b->height / b->scale);
	if (bw > w->frame.width)
		bw = w->frame.width;
	if (bh > w->frame.height)
		bh = w->frame.height;
	if (bw > maxw)
		bw = maxw;
	if (bh > maxh)
		bh = maxh;
	draw_image(srv, w, true, b->image, b->scale, opacity, x, y, bw, bh);
}

/*
 * Does w hide what is below its frame? Only when it is drawn without
 * blending (as composite_window does at opacity 1) over all of its
 * frame: a smaller buffer leaves the rest showing what is below.
 */
static bool
window_opaque(struct ws_window *w)
{
	struct ws_buffer *b = w->buffer;

	if (!w->visible || w->tile_for != NULL || b == NULL ||
	    w->frame.width <= 0 || w->frame.height <= 0)
		return false;
	if ((w->flags & WS_WINDOW_OPAQUE) == 0 &&
	    b->format != WS_FORMAT_XRGB8888)
		return false;
	return (int)(b->width / b->scale) >= w->frame.width &&
	    (int)(b->height / b->scale) >= w->frame.height;
}

/*
 * Walk the stack top-down and mark the windows not to draw in `region`
 * (points): those it doesn't meet, and those the opaque windows above
 * cover there. `bg` gets what no opaque window covers.
 */
static void
occlude(struct ws_server *srv, pixman_region32_t *region,
    pixman_region32_t *bg)
{
	pixman_region32_t vis;
	pixman_box32_t f;
	struct ws_window *w;
	bool hidden;

	pixman_region32_init(bg);
	pixman_region32_copy(bg, region);
	pixman_region32_init(&vis);
	for (w = srv->stack_top; w != NULL; w = w->below) {
		f = (pixman_box32_t){ w->frame.x, w->frame.y,
		    w->frame.x + w->frame.width, w->frame.y + w->frame.height };
		w->culled = true;
		if (w->frame.width <= 0 || w->frame.height <= 0 ||
		    pixman_region32_contains_rectangle(region, &f) ==
		    PIXMAN_REGION_OUT)
			continue;
		pixman_region32_intersect_rect(&vis, bg, f.x1, f.y1,
		    (unsigned)w->frame.width, (unsigned)w->frame.height);
		hidden = !pixman_region32_not_empty(&vis);
		if (hidden != w->occluded)
			ws_debug(hidden ? "window %u (%s) not drawn: covered" :
			    "window %u (%s) drawn again", w->id, w->title);
		w->occluded = hidden;
		w->culled = hidden;
		if (!hidden && window_opaque(w))
			pixman_region32_subtract(bg, bg, &vis);
	}
	pixman_region32_fini(&vis);
}

/* Composite `region` (points) and finish the frame; `out` gets what
   changed in backing pixels. */
static void
repaint_region(struct ws_server *srv, pixman_region32_t *region,
    pixman_region32_t *out)
{
	pixman_region32_t back, uncov, uncov_back;
	pixman_color_t bg;
	pixman_box32_t *ext, *bext, *b;
	struct ws_window *w;
	uint32_t c = srv->cfg.background;
	int n;

	region_to_back(srv, region, &back);
	srv->renderer->begin(srv, &back);
	ext = pixman_region32_extents(region);
	bext = pixman_region32_extents(&back);

	bg.red = (uint16_t)(((c >> 16) & 0xff) * 0x101);
	bg.green = (uint16_t)(((c >> 8) & 0xff) * 0x101);
	bg.blue = (uint16_t)((c & 0xff) * 0x101);
	bg.alpha = 0xffff;

	if (srv->ov.state != WS_OVERVIEW_STATE_CLOSED) {
		/* the window overview (overview.c) */
		srv->renderer->fill(srv, &bg, bext, 1);
		overview_composite(srv, region);
	} else {
		occlude(srv, region, &uncov);
		region_to_back(srv, &uncov, &uncov_back);
		b = pixman_region32_rectangles(&uncov_back, &n);
		if (n > 0)
			srv->renderer->fill(srv, &bg, b, n);
		pixman_region32_fini(&uncov_back);
		pixman_region32_fini(&uncov);
		bool bar_drawn = srv->bar_strips_height <= 0;
		bool copies_drawn = bar_drawn;

		for (w = srv->stack_bottom; w != NULL; w = w->above) {
			/* the menu bar strips, under the main-menu level:
			   below bars that older clients put at
			   WS_LEVEL_MAIN_MENU themselves too */
			if (!bar_drawn && w->level >= WS_LEVEL_MAIN_MENU) {
				menubar_composite(srv, region);
				bar_drawn = true;
			}
			/* the bar's dimmed copies on the other displays,
			   where the bar and its items would be */
			if (!copies_drawn && w->level > WS_LEVEL_STATUS_ITEM) {
				menubar_composite_copies(srv, region);
				copies_drawn = true;
			}
			/* the border is outside the frame: drawn anyway */
			if (w == srv->tiling.border)
				tiling_draw_border(srv, w);
			if (!w->culled) {
				if (window_blurs(srv, w))
					blur_under(srv, w);
				composite_window(srv, w, ext, 1.0);
			}
		}
		if (!bar_drawn)
			menubar_composite(srv, region);
		if (!copies_drawn)
			menubar_composite_copies(srv, region);
	}

	/* a drag's image, above everything but the cursor (drag.c) */
	drag_composite(srv);

	/* the capture indicator (capture.c), never in captured frames */
	if (srv->capture_indicator && !srv->capture_hide_overlays) {
		pixman_color_t ic;
		ws_rect_t r[4];
		int i;
		uint32_t col = WS_CAPTURE_BORDER_COLOR;

		ic.red = (uint16_t)(((col >> 16) & 0xff) * 0x101);
		ic.green = (uint16_t)(((col >> 8) & 0xff) * 0x101);
		ic.blue = (uint16_t)((col & 0xff) * 0x101);
		ic.alpha = 0xffff;
		capture_indicator_rects(srv, r);
		for (i = 0; i < 4; i++)
			shadow_fill(srv, &ic, r[i].x, r[i].y, r[i].width,
			    r[i].height);
	}

	if (!srv->cursor_hw && srv->cursor_visible && srv->cursor_image != NULL &&
	    !srv->capture_hide_cursor)
		draw_cursor(srv);

	srv->renderer->end(srv, &back, out);
	pixman_region32_fini(&back);
}

/*
 * The repaint window: how long before the next vblank a frame starts,
 * in µs; enough to draw it and still make that vblank. Waiting until
 * then lets every window that commits in between share the frame: drawn
 * the moment the first damage came, each window's commit took a refresh
 * of its own, and the others waited for the next (two 60 fps windows
 * got 30 each; an X window that commits often slowed every other).
 * WS_REPAINT_WINDOW_MS changes it; 0 repaints at once, as before.
 */
#define REPAINT_WINDOW_USEC	7000

static bool
repaint_later(struct ws_server *srv)
{
	static int64_t window = -1;
	uint64_t now, period, due;
	const char *e;

	if (window < 0) {
		e = getenv("WS_REPAINT_WINDOW_MS");
		window = e != NULL ? (int64_t)(atof(e) * 1000) :
		    REPAINT_WINDOW_USEC;
	}
	if (srv->headless || window == 0 || srv->presented_usec == 0)
		return false;
	period = srv->refresh_mhz != 0 ?
	    1000000000ULL / srv->refresh_mhz : 16667;
	if ((uint64_t)window >= period)
		return false;
	now = ws_now_usec();
	/* idle for a refresh or more: no frame to share, draw now */
	if (now - srv->presented_usec >= period)
		return false;
	due = srv->presented_usec + period - (uint64_t)window;
	if (now >= due)
		return false;
	ws_timer_set(srv, TIMER_REPAINT, (int)((due - now + 999) / 1000),
	    true);
	return true;
}

/*
 * May the first frame go to the screen (E93)? Only once client windows
 * cover every display that is on with opaque pixels, so no part of it is
 * the server's black background, or once a key or click asked for it.
 */
static bool
first_frame_ready(struct ws_server *srv)
{
	pixman_region32_t screen, bg;
	struct ws_display *d;
	bool ready;
	unsigned i;

	if (srv->headless || srv->screen_wanted)
		return true;
	pixman_region32_init(&screen);
	for (i = 0; i < srv->ndisplays; i++) {
		d = srv->displays[i];
		if (d->on && d->frame.width > 0 && d->frame.height > 0)
			pixman_region32_union_rect(&screen, &screen,
			    d->frame.x, d->frame.y,
			    (unsigned)d->frame.width,
			    (unsigned)d->frame.height);
	}
	occlude(srv, &screen, &bg);
	ready = pixman_region32_not_empty(&screen) &&
	    !pixman_region32_not_empty(&bg);
	pixman_region32_fini(&bg);
	pixman_region32_fini(&screen);
	return ready;
}

/* A key press or a click before the first frame: show the screen now. */
void
compositor_screen_wanted(struct ws_server *srv)
{
	if (srv->screen_shown || srv->screen_wanted)
		return;
	srv->screen_wanted = true;
	ws_info("first frame: input came first; showing the screen as it is");
}

/* Recomposite the damaged region and hand it to the output. */
void
compositor_repaint(struct ws_server *srv)
{
	pixman_region32_t region, out;
	struct ws_window *w;
	bool async;

	if (!srv->display_active || srv->present_pending || srv->main == NULL ||
	    srv->displays_asleep || srv->console_released)
		return;
	pixman_region32_intersect_rect(&srv->damage, &srv->damage, 0, 0,
	    srv->width, srv->height);
	if (!pixman_region32_not_empty(&srv->damage) ||
	    (!srv->screen_shown && !first_frame_ready(srv))) {
		/* Nothing changed, or nothing to show yet (the damage
		   stays for the first frame), but don't leave frame
		   requests hanging. */
		for (w = srv->windows; w != NULL; w = w->next)
			if (w->frame_requested) {
				w->frame_requested = false;
				send_frame_done(srv, w);
			}
		return;
	}
	if (repaint_later(srv))
		return;
	pixman_region32_init(&region);
	pixman_region32_copy(&region, &srv->damage);
	pixman_region32_clear(&srv->damage);
	if (srv->renderer->repaint != NULL)
		srv->renderer->repaint(srv, &region);
	blur_damage(srv, &region);

	tiles_render(srv);
	repaint_region(srv, &region, &out);
	if (srv->main != NULL) {
		/* captures are of the main display, in its pixels */
		pixman_region32_t cap;

		display_back_to_panel(srv->main, &out, &cap);
		capture_screen_damage(srv, &cap);
		pixman_region32_fini(&cap);
	}
	for (w = srv->windows; w != NULL; w = w->next)
		if (w->frame_requested) {
			w->frame_requested = false;
			w->frame_inflight = true;
		}
	async = srv->output->present(srv, &out);
	if (!srv->screen_shown) {
		srv->screen_shown = true;
		if (!srv->headless)
			ws_info("first frame: on the screen");
	}
	pixman_region32_fini(&out);
	pixman_region32_fini(&region);
	if (async)
		srv->present_pending = true;
	else
		compositor_present_done(srv);
}

/* ---- captures (capture.c) ---- */

/* Is the pointer drawn into the shadow (a software cursor)? */
bool
compositor_cursor_in_shadow(struct ws_server *srv)
{
	return !srv->cursor_hw && srv->cursor_visible &&
	    srv->cursor_image != NULL && srv->cursor_rect.width > 0;
}

/*
 * Captured frames leave out the capture indicator, and the software
 * cursor unless the stream wants it. Draw the parts of the shadow they
 * cover again without them (hide), copy, then with them (!hide): the
 * shadow ends up as it was, and nothing is presented in between.
 */
void
compositor_capture_overlays(struct ws_server *srv, bool hide, bool cursor)
{
	pixman_region32_t reg, out;
	ws_rect_t r[5];
	int i, n = 0;

	if (srv->out == NULL)
		return;		/* no readback from this renderer yet */
	if (srv->capture_indicator) {
		capture_indicator_rects(srv, r);
		n = 4;
	}
	if (cursor && compositor_cursor_in_shadow(srv))
		r[n++] = srv->cursor_rect;
	srv->capture_hide_overlays = hide;
	srv->capture_hide_cursor = hide && cursor;
	for (i = 0; i < n; i++) {
		if (r[i].width <= 0 || r[i].height <= 0)
			continue;
		pixman_region32_init_rect(&reg, r[i].x, r[i].y,
		    (unsigned)r[i].width, (unsigned)r[i].height);
		pixman_region32_intersect_rect(&reg, &reg, 0, 0, srv->width,
		    srv->height);
		if (pixman_region32_not_empty(&reg)) {
			repaint_region(srv, &reg, &out);
			pixman_region32_fini(&out);
		}
		pixman_region32_fini(&reg);
	}
}

/* ---- snapshots ---- */

/* A memfd holding the current screen as XRGB8888. */
int
snapshot_memfd(struct ws_server *srv, uint32_t *stride_out)
{
	uint32_t stride = srv->panel_width * 4;
	size_t size = (size_t)stride * srv->panel_height;
	pixman_image_t *dst;
	void *p;
	int fd;

	compositor_repaint(srv);
	if (srv->out == NULL)
		return -1;
	fd = memfd_create("WindowServer-snapshot", MFD_CLOEXEC);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return -1;
	}
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return -1;
	}
	dst = pixman_image_create_bits(PIXMAN_x8r8g8b8, (int)srv->panel_width,
	    (int)srv->panel_height, p, (int)stride);
	if (dst != NULL) {
		pixman_image_composite32(PIXMAN_OP_SRC, srv->out, NULL, dst,
		    0, 0, 0, 0, 0, 0, srv->panel_width, srv->panel_height);
		pixman_image_unref(dst);
	}
	munmap(p, size);
	*stride_out = stride;
	return fd;
}

/* A memfd holding display d's panel as XRGB8888 (the pixman
   renderer's views; WS_MSG_SNAPSHOT with a display). */
int
snapshot_display_memfd(struct ws_server *srv, struct ws_display *d,
    uint32_t *stride_out, uint32_t *width, uint32_t *height)
{
	uint32_t stride, w, h;
	size_t size;
	pixman_image_t *dst;
	void *p;
	int fd;

	compositor_repaint(srv);
	if (srv->out == NULL || d->view == NULL) {
		errno = ENOTSUP;
		return -1;
	}
	w = (uint32_t)pixman_image_get_width(d->view);
	h = (uint32_t)pixman_image_get_height(d->view);
	stride = w * 4;
	size = (size_t)stride * h;
	fd = memfd_create("WindowServer-snapshot", MFD_CLOEXEC);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return -1;
	}
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return -1;
	}
	dst = pixman_image_create_bits(PIXMAN_x8r8g8b8, (int)w, (int)h, p,
	    (int)stride);
	if (dst != NULL) {
		pixman_image_composite32(PIXMAN_OP_SRC, d->view, NULL, dst,
		    0, 0, 0, 0, 0, 0, w, h);
		pixman_image_unref(dst);
	}
	munmap(p, size);
	*stride_out = stride;
	*width = w;
	*height = h;
	return fd;
}

int
snapshot_write_ppm(struct ws_server *srv, const char *path)
{
	const uint32_t *px;
	unsigned char *row;
	uint32_t x, y, stride;
	FILE *f;

	compositor_repaint(srv);
	if (srv->out == NULL)
		return -1;
	f = fopen(path, "wb");
	if (f == NULL)
		return -1;
	row = malloc((size_t)srv->panel_width * 3);
	if (row == NULL) {
		fclose(f);
		return -1;
	}
	px = pixman_image_get_data(srv->out);
	stride = (uint32_t)pixman_image_get_stride(srv->out) / 4;
	fprintf(f, "P6\n%u %u\n255\n", srv->panel_width, srv->panel_height);
	for (y = 0; y < srv->panel_height; y++) {
		for (x = 0; x < srv->panel_width; x++) {
			uint32_t p = px[y * stride + x];

			row[x * 3] = (unsigned char)(p >> 16);
			row[x * 3 + 1] = (unsigned char)(p >> 8);
			row[x * 3 + 2] = (unsigned char)p;
		}
		fwrite(row, 3, srv->panel_width, f);
	}
	free(row);
	return fclose(f);
}

/* ---- headless output: the shadow image is the screen ---- */

static bool
headless_present(struct ws_server *srv, pixman_region32_t *damage)
{
	(void)srv;
	(void)damage;
	return false;
}

const struct ws_output_ops headless_output_ops = {
	.name = "headless",
	.present = headless_present,
};
