/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * WindowServer: start-up, the kqueue event loop and shutdown.
 *
 *   WindowServer [--headless WIDTHxHEIGHT] [options]
 *
 * The event loop is single-threaded. The only other thread receives
 * Mach messages and hands them over through a pipe (see mach.c).
 */

#include <sys/types.h>
#include <sys/event.h>

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "server.h"

#define DEFAULT_CONFIG	"/System/Library/Preferences/org.nextbsd.WindowServer.plist"

static struct ws_server server;

void
ws_kq_add_fd(struct ws_server *srv, int fd, int filter, void *udata)
{
	struct kevent kev;

	EV_SET(&kev, (uintptr_t)fd, (short)filter, EV_ADD | EV_ENABLE, 0, 0,
	    udata);
	if (kevent(srv->kq, &kev, 1, NULL, 0, NULL) < 0)
		ws_warn("kevent add fd %d: %s", fd, strerror(errno));
}

void
ws_kq_del_fd(struct ws_server *srv, int fd, int filter)
{
	struct kevent kev;

	EV_SET(&kev, (uintptr_t)fd, (short)filter, EV_DELETE, 0, 0, NULL);
	(void)kevent(srv->kq, &kev, 1, NULL, 0, NULL);
}

void
ws_timer_set(struct ws_server *srv, int ident, int ms, bool oneshot)
{
	struct kevent kev;

	if (ms < 1)
		ms = 1;
	EV_SET(&kev, (uintptr_t)ident, EVFILT_TIMER,
	    EV_ADD | EV_ENABLE | (oneshot ? EV_ONESHOT : 0), 0, ms, NULL);
	if (kevent(srv->kq, &kev, 1, NULL, 0, NULL) < 0)
		ws_warn("kevent timer: %s", strerror(errno));
}

/*
 * Arm TIMER_HOUSEKEEPING for the earliest pending deadline -- a socket
 * that hasn't authenticated, a consent request with no answer -- or cancel
 * it when nothing is pending. Called whenever one is created and after the
 * timer fires; a deadline met early just finds nothing when it fires.
 */
void
ws_deadlines_arm(struct ws_server *srv)
{
	uint64_t next, c, now;

	next = clients_next_deadline(srv);
	c = capture_next_deadline(srv);
	if (c != 0 && (next == 0 || c < next))
		next = c;
	if (next == 0) {
		ws_timer_cancel(srv, TIMER_HOUSEKEEPING);
		return;
	}
	now = ws_now_usec();
	ws_timer_set(srv, TIMER_HOUSEKEEPING,
	    next > now ? (int)((next - now) / 1000) + 1 : 1, true);
}

void
ws_timer_cancel(struct ws_server *srv, int ident)
{
	struct kevent kev;

	EV_SET(&kev, (uintptr_t)ident, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
	(void)kevent(srv->kq, &kev, 1, NULL, 0, NULL);
}

void
ws_quit(struct ws_server *srv)
{
	srv->running = false;
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: WindowServer [--headless WIDTHxHEIGHT] [--config FILE]\n"
	    "                    [--socket PATH] [--service NAME]\n"
	    "                    [--mm WIDTHxHEIGHT] [--no-drop] [-v]\n");
	exit(2);
}

static void
handle_signal(struct ws_server *srv, int sig)
{
	switch (sig) {
	case SIGUSR1:
		if (snapshot_write_ppm(srv, srv->cfg.snapshot_path) == 0)
			ws_info("snapshot written to %s", srv->cfg.snapshot_path);
		else
			ws_warn("snapshot to %s failed: %s",
			    srv->cfg.snapshot_path, strerror(errno));
		break;
	case SIGHUP:
		/* Read the system's settings again, as Darwin daemons do. */
		ws_info("SIGHUP: reading %s again", srv->config_path);
		(void)settings_reload_system(srv);
		break;
	default:
		ws_info("signal %d: shutting down", sig);
		ws_quit(srv);
		break;
	}
}

static void
handle_kevent(struct ws_server *srv, struct kevent *kev)
{
	uintptr_t tag = (uintptr_t)kev->udata;
	int type;

	if (kev->filter == EVFILT_SIGNAL) {
		handle_signal(srv, (int)kev->ident);
		return;
	}
	if (ws_events_handle(srv, kev))
		return;
	if (kev->filter == EVFILT_TIMER) {
		if (kev->ident == TIMER_REPEAT)
			keyboard_repeat_fire(srv);
		else if (kev->ident == TIMER_HOUSEKEEPING) {
			clients_housekeeping(srv);
			ws_deadlines_arm(srv);
		}
		else if (kev->ident == TIMER_NIGHT_SHIFT)
			display_night_shift(srv);
		else if (kev->ident == TIMER_DISPLAY_REVERT)
			display_revert_fire(srv);
		else if (kev->ident == TIMER_MENU_BAR)
			menubar_timer(srv);
		else if (kev->ident == TIMER_MOMENTUM)
			scroll_momentum_fire(srv);
		else if (kev->ident == TIMER_OVERVIEW)
			overview_anim_fire(srv);
		else if (kev->ident == TIMER_DRAG)
			drag_timer_fire(srv);
		/* TIMER_CAPTURE: a frame is due; the loop sends it */
		/* TIMER_REPAINT: the repaint window opened; the loop draws */
		return;
	}
	type = tag < 64 ? (int)tag : *(int *)kev->udata;
	switch (type) {
	case SRC_MACH:
		mach_ipc_drain(srv);
		break;
	case SRC_LISTEN:
		socket_accept(srv);
		break;
	case SRC_CONN:
		conn_readable(srv, kev->udata);
		break;
	case SRC_CLIENT: {
		struct ws_client *c = kev->udata;

		if (c->dead)
			break;
		if (kev->filter == EVFILT_WRITE)
			client_writable(srv, c);
		else
			client_readable(srv, c);
		break;
	}
	case SRC_INPUT:
		input_readable(srv);
		break;
	case SRC_DRM:
		drm_readable(srv);
		break;
	case SRC_HOTPLUG:
		drm_hotplug_readable(srv);
		break;
	default:
		break;
	}
}

static int
parse_size(const char *s, uint32_t *w, uint32_t *h)
{
	unsigned a, b;

	if (sscanf(s, "%ux%u", &a, &b) != 2 || a < 64 || b < 64 ||
	    a > 16384 || b > 16384)
		return -1;
	*w = a;
	*h = b;
	return 0;
}

int
main(int argc, char **argv)
{
	static const struct option longopts[] = {
		{ "headless", required_argument, NULL, 'H' },
		{ "mm", required_argument, NULL, 'm' },
		{ "config", required_argument, NULL, 'c' },
		{ "socket", required_argument, NULL, 's' },
		{ "service", required_argument, NULL, 'S' },
		{ "no-drop", no_argument, NULL, 'n' },
		{ "verbose", no_argument, NULL, 'v' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGUSR1 };
	struct ws_server *srv = &server;
	const char *config_path = DEFAULT_CONFIG;
	const char *opt_socket = NULL, *opt_service = NULL;
	struct kevent kev, events[64];
	struct ws_display *d;
	uint32_t headless_w = 0, headless_h = 0, mm_w = 0, mm_h = 0;
	bool no_drop = false;
	int ch, n, i, status = 1;
	size_t s;

	memset(srv, 0, sizeof(*srv));
	srv->listen_fd = -1;
	srv->keymap_fd = -1;
	srv->next_client_id = 1;
	srv->display_status_seen = -1;
	srv->next_window_id = 1;

	while ((ch = getopt_long(argc, argv, "vh", longopts, NULL)) != -1) {
		switch (ch) {
		case 'H':
			if (parse_size(optarg, &headless_w, &headless_h) < 0)
				usage();
			srv->headless = true;
			break;
		case 'm':
			/* headless: a physical size, as an EDID's (tests) */
			if (sscanf(optarg, "%ux%u", &mm_w, &mm_h) != 2)
				usage();
			break;
		case 'c':
			config_path = optarg;
			break;
		case 's':
			opt_socket = optarg;
			break;
		case 'S':
			opt_service = optarg;
			break;
		case 'n':
			no_drop = true;
			break;
		case 'v':
			ws_log_level = WS_LOG_DEBUG;
			break;
		default:
			usage();
		}
	}

	srv->config_path = config_path;
	srv->opt_socket = opt_socket;
	srv->opt_service = opt_service;
	settings_init(srv);

	srv->kq = kqueue();
	if (srv->kq < 0) {
		ws_err("kqueue: %s", strerror(errno));
		return 1;
	}
	signal(SIGPIPE, SIG_IGN);
	for (s = 0; s < sizeof(sigs) / sizeof(sigs[0]); s++) {
		signal(sigs[s], SIG_IGN);	/* kqueue still sees them */
		EV_SET(&kev, (uintptr_t)sigs[s], EVFILT_SIGNAL, EV_ADD, 0, 0,
		    NULL);
		kevent(srv->kq, &kev, 1, NULL, 0, NULL);
	}

	ws_info("starting (%s mode)", srv->headless ? "headless" : "DRM");
	if (mach_ipc_start(srv) < 0 || socket_listen(srv) < 0)
		goto out;

	if (srv->headless) {
		/* one display, the headless server's own "built-in" one;
		   tests plug in more (WS_INJECT_DISPLAY) */
		srv->output = &headless_output_ops;
		d = display_add(srv);
		if (d == NULL)
			goto out;
		d->builtin = true;
		d->panel_width = headless_w;
		d->panel_height = headless_h;
		d->refresh_mhz = 60000;
		d->mm_width = mm_w;
		d->mm_height = mm_h;
		d->edid_trusted = mm_w != 0;
		strlcpy(d->connector, "headless", sizeof(d->connector));
	} else {
		/*
		 * Devices first, while still root. A display first: never
		 * take the screen for nothing. There is no VT (#1124): the
		 * screen is WindowServer's while it is DRM master. The kernel
		 * console releases it when WindowServer becomes master and
		 * takes it back when master is dropped or the card is closed,
		 * crash or SIGKILL included (#1073), as XNU's console does
		 * for its WindowServer.
		 */
		n = drm_wait(srv);
		if (n != 0) {
			if (n > 0)
				status = 0;	/* SIGTERM while waiting */
			goto out;
		}
		if (drm_open(srv) < 0)
			goto out;
		if (input_open(srv) < 0)
			ws_warn("no input devices; continuing without input");
	}
	if (keyboard_init(srv) < 0)
		goto out;
	if (!no_drop && privs_drop(srv) < 0)
		goto out;

	if (srv->headless && strcmp(srv->cfg.display_store,
	    "/Local/Library/Preferences/org.nextbsd.windowserver.displays.plist") == 0)
		srv->cfg.display_store[0] = '\0';	/* tests keep nothing */
	display_init(srv);
	if (compositor_init(srv) < 0)
		goto out;
	screen_usable_compute(srv, &srv->usable);
	tiling_init(srv);
	if (tile_init(srv) < 0)
		goto out;
	srv->started = true;
	srv->display_active = true;
	{
		ws_rect_t m = display_main_frame(srv);

		srv->ptr_x = m.x + m.width / 2;
		srv->ptr_y = m.y + m.height / 2;
	}
	if (cursor_init(srv) < 0)
		goto out;
	if (!srv->headless && drm_start(srv) < 0)
		goto out;
	/* No housekeeping tick (#1116): state changes arrive as
	   notifications, deadlines as one-shot timers. */
	ws_events_start(srv);
	display_status_start(srv);
	settings_start(srv);
	display_night_shift(srv);
	ws_deadlines_arm(srv);
	ws_info("ready: %ux%u, service %s", srv->width, srv->height,
	    srv->cfg.service_name);

	srv->running = true;
	while (srv->running) {
		compositor_repaint(srv);
		capture_flush(srv);
		n = kevent(srv->kq, NULL, 0, events,
		    (int)(sizeof(events) / sizeof(events[0])), NULL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			ws_err("kevent: %s", strerror(errno));
			break;
		}
		for (i = 0; i < n; i++)
			handle_kevent(srv, &events[i]);
		clients_reap(srv);
		tiling_flush(srv);
		dock_flush(srv);
		overview_flush(srv);
	}
	status = 0;

out:
	{
		struct ws_client *c;

		for (c = srv->clients; c != NULL; c = c->next)
			client_destroy(srv, c);
		clients_reap(srv);
	}
	capture_fini(srv);
	drag_fini(srv);
	cursor_fini(srv);
	overview_fini(srv);
	tiling_fini(srv);
	tile_fini(srv);
	/* the renderer's GPU buffers go before the DRM device does */
	compositor_fini(srv);
	if (srv->output != NULL && srv->output->shutdown != NULL)
		srv->output->shutdown(srv);
	input_close(srv);
	keyboard_fini(srv);
	socket_cleanup(srv);
	ws_info("exiting");
	return status;
}
