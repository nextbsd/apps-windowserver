/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Giving the screen to the text console, for loginwindow's >console
 * (nextbsd/nextbsd#1125), the XNU way: there is no VT (#1124). The
 * screen is WindowServer's while it is DRM master. Dropping master gives
 * it to the kernel console (kPEAcquireScreen, #1073), and becoming
 * master again takes it back (kPEReleaseScreen).
 *
 * While the console has it, WindowServer draws nothing, ignores input
 * (the keys are the text console's: libinput's events are dropped) and
 * leaves display sleep and connector changes until it has the screen
 * again. The connection that gave the screen away asks for it back, and
 * if it goes away first (loginwindow crashed or was stopped) the screen
 * comes back anyway, so the console can't keep it by accident.
 *
 * Threads: drm_open() opens the card on the main thread, and requests are
 * handled on the main thread too (mach.c only queues them). That matters:
 * once WindowServer runs as _windowserver, our drm-kmod lets a process
 * that was master SET_MASTER again only from the thread that opened the
 * card (nextbsd/nextbsd#1132). So drop and set master only from here,
 * never from a dispatch queue or the Mach thread.
 */

#include <sys/types.h>

#include <errno.h>
#include <string.h>

#include "server.h"

int
console_release(struct ws_server *srv, struct ws_client *c)
{
	int err;

	if (srv->headless || srv->output == NULL ||
	    srv->output->release_screen == NULL)
		return ENOTSUP;
	if (srv->console_released)
		return srv->console_owner == c ? 0 : EBUSY;
	err = srv->output->release_screen(srv);
	if (err != 0) {
		ws_warn("can't give the screen to the console: %s",
		    strerror(err));
		damage_all(srv);	/* the next frame sets the mode */
		return err;
	}
	srv->console_released = true;
	srv->console_owner = c;
	ws_info("screen given to the console (%s, pid %d)", c->app_name,
	    (int)c->pid);
	return 0;
}

int
console_acquire(struct ws_server *srv)
{
	int err;

	if (!srv->console_released)
		return 0;
	err = srv->output->acquire_screen(srv);
	if (err != 0) {
		ws_err("can't take the screen back from the console: %s",
		    strerror(err));
		return err;
	}
	srv->console_released = false;
	srv->console_owner = NULL;
	/* someone was at the console: the displays are awake */
	display_sleep(srv, false);
	ws_events_declare_activity("screen taken back from the console");
	damage_all(srv);
	cursor_moved(srv);
	ws_info("screen taken back from the console");
	return 0;
}

/* A connection went away: if it held the console, take the screen back. */
void
console_client_gone(struct ws_server *srv, struct ws_client *c)
{
	if (!srv->console_released || srv->console_owner != c)
		return;
	ws_info("%s (pid %d) went away while the console had the screen",
	    c->app_name, (int)c->pid);
	if (console_acquire(srv) != 0) {
		/* a fresh WindowServer opens the card as root */
		ws_err("exiting, so launchd starts WindowServer again");
		srv->running = false;
	}
}
