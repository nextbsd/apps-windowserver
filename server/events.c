/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * State changes by notification, the XNU way (nextbsd/nextbsd#1116).
 *
 * WindowServer used to wake every 2 s to ask: had powerd's display state
 * changed (notify_check), had the console user changed (a scan of
 * loginwindow's session records), was a Night Shift step due, had a
 * half-open connection timed out. A Mac's WindowServer asks none of
 * these; it is told:
 *
 *  - the display state is a notify(3) name powerd posts
 *    (com.apple.iokit.hid.displayStatus), delivered as a Mach message
 *    (notify_register_mach_port) to a dispatch source;
 *  - the console user is State:/Users/ConsoleUser in configd, which
 *    loginwindow sets after it writes the session record and clears after
 *    it removes it, here through SCDynamicStore notification keys;
 *  - a set clock or a new time zone (com.apple.system.clock_set,
 *    com.apple.system.timezone) moves the next Night Shift change, as a
 *    CFRunLoop's significant-time-change does on a Mac.
 *
 * Both callbacks run on one dispatch queue (function callbacks, no blocks:
 * the server links no blocks runtime) and only trigger an EVFILT_USER
 * event on the server's kqueue; the main loop does the work, so everything
 * the server owns keeps its single thread. Night Shift and the connection
 * timeouts are one-shot timers armed for the next moment something is due
 * (display.c, client.c), not ticks.
 */

#include <IOKit/pwr_mgt/IOPMLib.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>

#include <sys/types.h>
#include <sys/event.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "server.h"

/*
 * libnotify (-lnotify). The installed <notify.h> includes <os/base.h>,
 * which isn't installed, so the calls used are declared here as notify.h
 * declares them (display.c does the same).
 */
#define NOTIFY_STATUS_OK	0
uint32_t notify_register_mach_port(const char *, mach_port_t *, int, int *);
uint32_t notify_get_state(int, uint64_t *);

static dispatch_queue_t	ev_queue;
static SCDynamicStoreRef ev_store;
static int		ev_display_token = -1;
static struct ws_server	*ev_srv;

static void
ev_trigger(uintptr_t ident)
{
	struct kevent kev;

	EV_SET(&kev, ident, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
	(void)kevent(ev_srv->kq, &kev, 1, NULL, 0, NULL);
}

/*
 * Each notify(3) name on its own Mach port and dispatch source. (One port
 * for all of them, told apart by msgh_id, lost the other names' posts in
 * WindowServer.)
 */
struct ev_name {
	const char	*name;
	uintptr_t	 ident;
	int		*token;		/* NULL: not kept */
	mach_port_t	 port;
	dispatch_source_t src;
};

/* On ev_queue: a name was posted; empty its port, tell the main loop. */
static void
ev_posted(void *ctx)
{
	struct ev_name *n = ctx;
	union {
		mach_msg_header_t	h;
		char			buf[256];
	} m;

	for (;;) {
		memset(&m.h, 0, sizeof(m.h));
		if (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		    sizeof(m), n->port, 0, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
			break;
		mach_msg_destroy(&m.h);
	}
	ev_trigger(n->ident);
}

static bool
ev_watch(struct ev_name *n)
{
	int token;

	if (notify_register_mach_port(n->name, &n->port, 0, &token) !=
	    NOTIFY_STATUS_OK)
		return false;
	n->src = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV,
	    n->port, 0, ev_queue);
	if (n->src == NULL)
		return false;
	if (n->token != NULL)
		*n->token = token;
	dispatch_set_context(n->src, n);
	dispatch_source_set_event_handler_f(n->src, ev_posted);
	dispatch_resume(n->src);
	return true;
}

static struct ev_name ev_names[] = {
	{ WS_DISPLAY_STATUS_KEY, WS_EV_DISPLAY_STATUS, &ev_display_token,
	    MACH_PORT_NULL, NULL },
	{ WS_CLOCK_SET_KEY, WS_EV_CLOCK, NULL, MACH_PORT_NULL, NULL },
	{ WS_TIME_ZONE_KEY, WS_EV_CLOCK, NULL, MACH_PORT_NULL, NULL },
};

static void
ev_console_changed(SCDynamicStoreRef store, CFArrayRef keys, void *info)
{
	(void)store;
	(void)keys;
	(void)info;
	ev_trigger(WS_EV_CONSOLE_USER);
}

static int
ev_add(struct ws_server *srv, uintptr_t ident)
{
	struct kevent kev;

	EV_SET(&kev, ident, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
	return kevent(srv->kq, &kev, 1, NULL, 0, NULL);
}

/*
 * The display state powerd has published, read on the main thread. 1
 * (awake) when it can't be read: a display that never sleeps is the safe
 * failure.
 */
int
ws_events_display_state(void)
{
	uint64_t state = 1;

	if (ev_display_token < 0 ||
	    notify_get_state(ev_display_token, &state) != NOTIFY_STATUS_OK)
		return 1;
	return state != 0;
}

/*
 * Tell powerd someone is here (IOPMAssertionDeclareUserActivity), as a
 * Mac's WindowServer does when it puts something on the screen: powerd
 * restarts its idle timer, so display sleep comes after the usual idle
 * time from now rather than never (its state, already "asleep", would
 * otherwise not change again until input).
 */
void
ws_events_declare_activity(const char *why)
{
	IOPMAssertionID id = kIOPMNullAssertionID;
	CFStringRef name;
	IOReturn r;

	name = CFStringCreateWithCString(NULL, why, kCFStringEncodingUTF8);
	if (name == NULL)
		return;
	r = IOPMAssertionDeclareUserActivity(name, kIOPMUserActiveLocal, &id);
	CFRelease(name);
	if (r != kIOReturnSuccess)
		ws_warn("powerd: can't declare user activity (0x%x)",
		    (unsigned)r);
}

void
ws_events_start(struct ws_server *srv)
{
	SCDynamicStoreContext ctx = { 0, NULL, NULL, NULL, NULL };
	CFStringRef key;
	CFArrayRef keys;
	size_t i;

	ev_srv = srv;
	if (ev_add(srv, WS_EV_DISPLAY_STATUS) < 0 ||
	    ev_add(srv, WS_EV_CONSOLE_USER) < 0 ||
	    ev_add(srv, WS_EV_CLOCK) < 0) {
		ws_warn("kevent EVFILT_USER: %s; display sleep and console "
		    "user changes won't be followed", strerror(errno));
		return;
	}
	ev_queue = dispatch_queue_create("org.nextbsd.windowserver.events",
	    NULL);
	if (ev_queue == NULL) {
		ws_warn("can't create the notification queue");
		return;
	}

	for (i = 0; !srv->headless &&
	    i < sizeof(ev_names) / sizeof(ev_names[0]); i++)
		if (!ev_watch(&ev_names[i])) {
			if (ev_names[i].token != NULL)
				*ev_names[i].token = -1;
			ws_warn("notify(3) %s: can't register; %s",
			    ev_names[i].name,
			    ev_names[i].ident == WS_EV_DISPLAY_STATUS ?
			    "the displays never sleep" :
			    "Night Shift won't follow a clock change");
		}

	ev_store = SCDynamicStoreCreate(NULL, CFSTR("WindowServer"),
	    ev_console_changed, &ctx);
	key = SCDynamicStoreKeyCreateConsoleUser(NULL);
	keys = key != NULL ? CFArrayCreate(NULL, (const void **)&key, 1,
	    &kCFTypeArrayCallBacks) : NULL;
	if (ev_store == NULL || keys == NULL ||
	    !SCDynamicStoreSetNotificationKeys(ev_store, keys, NULL) ||
	    !SCDynamicStoreSetDispatchQueue(ev_store, ev_queue)) {
		ws_warn("configd: can't watch State:/Users/ConsoleUser (%s); "
		    "a change of console user won't switch settings",
		    SCErrorString(SCError()));
		if (ev_store != NULL) {
			CFRelease(ev_store);
			ev_store = NULL;
		}
	}
	if (keys != NULL)
		CFRelease(keys);
	if (key != NULL)
		CFRelease(key);
}

/* An EVFILT_USER event from the queue above; false if it isn't ours. */
bool
ws_events_handle(struct ws_server *srv, const struct kevent *kev)
{
	if (kev->filter != EVFILT_USER)
		return false;
	switch (kev->ident) {
	case WS_EV_DISPLAY_STATUS:
		display_status_changed(srv, ws_events_display_state());
		return true;
	case WS_EV_CONSOLE_USER:
		settings_console_changed(srv);
		return true;
	case WS_EV_CLOCK:
		/* a new zone is read again; then the Night Shift timer is
		   re-armed from the new time */
		tzset();
		display_night_shift(srv);
		return true;
	default:
		return false;
	}
}
