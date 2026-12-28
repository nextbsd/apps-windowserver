/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Waiting for the display, the XNU way (nextbsd/nextbsd#1059).
 *
 * At boot launchd starts WindowServer before kextd has loaded the GPU kext
 * (VideoCore6KMS on a Pi 500+ comes about 10 s later). WindowServer must
 * not take the screen before there is a display to draw on: taking it and then
 * exiting would end the boot splash and leave the text console on screen
 * (nextbsd/nextbsd#542).
 *
 * The kernel publishes an IOFramebuffer entry in the IORegistry for each
 * DRM device that does modesetting, once its driver has registered it
 * (nextbsd/nextbsd#1066), and sends kIOMessageServicePropertyChange to
 * that entry when a connector is plugged or unplugged. So, as XNU's
 * WindowServer does, drm_wait() asks IOKit to tell it:
 *
 *  - a kIOFirstMatchNotification on IOFramebuffer, whose arming iterator
 *    also hands over the entries that already exist (a WindowServer that
 *    launchd restarted);
 *  - for each IOFramebuffer, a kIOGeneralInterest notification, so a
 *    device with nothing plugged in is looked at again when a display is
 *    connected.
 *
 * Each time, the entry's /dev/dri/cardN is opened to see whether it has a
 * connected display with modes; the first that has one (or cfg.drm_device,
 * when set) is the one. Until then the main thread sleeps in kevent() on
 * a kqueue of its own and the kernel's Mach message wakes it (the callback
 * triggers an EVFILT_USER event): no polling, no timeout. That kqueue also
 * watches SIGTERM and SIGINT, so a SIGTERM from launchd ends the wait too.
 * It must not be the server's: the server's kqueue already carries the
 * client socket and the Mach service port, and a client connecting before
 * there is a display (loginwindow, the Dock) left them readable, so
 * kevent() returned at once, forever: the wait spun at 100% CPU, measured
 * on a Pi 500+ with VideoCore6KMS loaded two minutes late. Those clients
 * are served once the display is up. The splash and its spinner stay on
 * screen meanwhile.
 */

#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include <sys/types.h>
#include <sys/event.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "server.h"

#define	FB_CLASS	"IOFramebuffer"
#define	FB_DEVNODE_KEY	"org.nextbsd.DevNode"
#define	FB_MAX		16
#define	FB_READY_EV	0xfb0a1u	/* EVFILT_USER ident on srv->kq */

static struct {
	struct ws_server	*srv;
	int			kq;	/* drm_wait()'s own */
	bool			found;
	char			path[64];
	io_object_t		notes[FB_MAX];
	int			nnotes;
} fw;

/* The entry's /dev/dri/cardN, from org.nextbsd.DevNode. */
static bool
fb_devnode(io_service_t svc, char *out, size_t len)
{
	CFStringRef key;
	CFTypeRef v;
	bool ok = false;

	key = CFStringCreateWithCString(NULL, FB_DEVNODE_KEY,
	    kCFStringEncodingUTF8);
	if (key == NULL)
		return false;
	v = IORegistryEntryCreateCFProperty(svc, key, NULL, 0);
	CFRelease(key);
	if (v == NULL)
		return false;
	if (CFGetTypeID(v) == CFStringGetTypeID())
		ok = CFStringGetCString(v, out, (CFIndex)len,
		    kCFStringEncodingUTF8);
	CFRelease(v);
	return ok;
}

/* Is this the display to use? Runs on the notification queue. */
static void
fb_check(io_service_t svc)
{
	struct ws_server *srv = fw.srv;
	struct kevent kev;
	char path[64];

	if (fw.found || !fb_devnode(svc, path, sizeof(path)))
		return;
	if (srv->cfg.drm_device[0] != '\0' &&
	    strcmp(path, srv->cfg.drm_device) != 0)
		return;
	if (!drm_card_ready(path))
		return;
	strlcpy(fw.path, path, sizeof(fw.path));
	fw.found = true;
	EV_SET(&kev, FB_READY_EV, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
	(void)kevent(fw.kq, &kev, 1, NULL, 0, NULL);
}

static void
fb_interest(void *refcon, io_service_t svc, natural_t type, void *arg)
{
	(void)refcon;
	(void)arg;
	if (type == kIOMessageServicePropertyChange)
		fb_check(svc);
}

static void
fb_matched(void *refcon, io_iterator_t it)
{
	IONotificationPortRef port = refcon;
	io_object_t svc;

	char path[64];

	while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		/*
		 * Interest first, so a connect after the check isn't missed.
		 * Only on the entries with a card to open: a CRTC's
		 * IOFramebuffer (drm.ko's bridge, graphics#131) or
		 * IOBootFramebuffer has none, and a watch there would only
		 * hold its connect counter until this wait ends.
		 */
		if (!fw.found && fw.nnotes < FB_MAX &&
		    fb_devnode(svc, path, sizeof(path)) &&
		    IOServiceAddInterestNotification(port, svc,
		    kIOGeneralInterest, fb_interest, NULL,
		    &fw.notes[fw.nnotes]) == KERN_SUCCESS)
			fw.nnotes++;
		fb_check(svc);
		IOObjectRelease(svc);
	}
}

struct fb_arm {
	IONotificationPortRef	port;
	io_iterator_t		it;
};

/* On q: hand over the IOFramebuffers that exist already, and arm. */
static void
fb_arm(void *ctx)
{
	struct fb_arm *a = ctx;

	fb_matched(a->port, a->it);
}

/* On q, after the last callback: drop the interest watches. */
static void
fb_disarm(void *ctx)
{
	struct fb_arm *a = ctx;
	int i;

	for (i = 0; i < fw.nnotes; i++)
		IOObjectRelease(fw.notes[i]);
	fw.nnotes = 0;
	IOObjectRelease(a->it);
}

/* On q: has fb_check() found the display? */
static void
fb_found(void *ctx)
{
	*(bool *)ctx = fw.found;
}

/*
 * Sleep until a display device with a connected display exists (the one
 * drm_open() then picks), and return 0. -1 if the IORegistry can't be
 * watched (a kernel without /dev/ioregistry); 1 if SIGTERM or SIGINT
 * arrived first, so the server should exit cleanly. Other signals that
 * arrive meanwhile are dropped: there is nothing yet for them to act on.
 */
int
drm_wait(struct ws_server *srv)
{
	struct fb_arm a = { NULL, IO_OBJECT_NULL };
	dispatch_queue_t q;
	struct timespec t0, t1;
	struct kevent kev, kevs[3];
	kern_return_t kr;
	bool found = false, said = false;
	long ms;
	int fd, kq, n, quit = 0;

	fd = open("/dev/ioregistry", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		ws_err("no /dev/ioregistry: can't wait for a display");
		return -1;
	}
	close(fd);

	/* Only the display and the two signals that end the wait. */
	kq = kqueue();
	if (kq < 0) {
		ws_err("kqueue: %s", strerror(errno));
		return -1;
	}
	EV_SET(&kevs[0], FB_READY_EV, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0,
	    NULL);
	EV_SET(&kevs[1], SIGTERM, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
	EV_SET(&kevs[2], SIGINT, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
	if (kevent(kq, kevs, 3, NULL, 0, NULL) < 0) {
		ws_err("kevent: %s", strerror(errno));
		close(kq);
		return -1;
	}
	memset(&fw, 0, sizeof(fw));
	fw.srv = srv;
	fw.kq = kq;
	q = dispatch_queue_create("org.nextbsd.windowserver.fbwait", NULL);
	a.port = IONotificationPortCreate(kIOMainPortDefault);
	if (q == NULL || a.port == NULL) {
		ws_err("can't create an IOKit notification port");
		close(kq);
		return -1;
	}
	IONotificationPortSetDispatchQueue(a.port, q);

	clock_gettime(CLOCK_MONOTONIC, &t0);
	/* Consumes the matching dictionary. The arming iterator is drained
	 * on q, like every later callback, so fw has a single writer. */
	kr = IOServiceAddMatchingNotification(a.port,
	    kIOFirstMatchNotification, IOServiceMatching(FB_CLASS),
	    fb_matched, a.port, &a.it);
	if (kr != KERN_SUCCESS) {
		ws_err("IOFramebuffer matching notification failed: 0x%x",
		    (unsigned)kr);
		IONotificationPortDestroy(a.port);
		close(kq);
		return -1;
	}
	dispatch_sync_f(q, &a, fb_arm);

	for (;;) {
		dispatch_sync_f(q, &found, fb_found);
		if (found)
			break;
		if (!said) {
			ws_info("waiting for a display (IOFramebuffer)");
			said = true;
		}
		n = kevent(kq, NULL, 0, &kev, 1, NULL);
		if (n < 0 && errno != EINTR) {
			ws_err("kevent: %s", strerror(errno));
			quit = -1;
			break;
		}
		if (n > 0 && kev.filter == EVFILT_SIGNAL &&
		    (kev.ident == SIGTERM || kev.ident == SIGINT)) {
			ws_info("signal %d while waiting for a display: "
			    "shutting down", (int)kev.ident);
			quit = 1;
			break;
		}
	}

	dispatch_sync_f(q, &a, fb_disarm);
	IONotificationPortDestroy(a.port);
	dispatch_release(q);
	fw.kq = -1;
	close(kq);
	if (quit != 0)
		return quit;

	clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_nsec - t0.tv_nsec) / 1000000;
	ws_info("%s: display ready after %ld ms", fw.path, ms);
	return 0;
}

/*
 * Following the display's connectors (nextbsd/nextbsd#1059). Once the
 * card is open, drm_watch_start() keeps a kIOGeneralInterest notification
 * on its IOFramebuffer. The kernel sends kIOMessageServicePropertyChange
 * there for each connector change (iokit_drm.c), and the callback writes
 * a byte to a pipe that the main loop's kqueue watches (SRC_HOTPLUG); a
 * full pipe means a change is already pending, so bursts coalesce. The
 * main loop then probes the connectors once. Nothing is checked on a
 * timer.
 *
 * The IOFramebuffer's connect counter (nextbsd/nextbsd#1066) also sends
 * kIOMessageServiceIsSuspended, argument[0] = 1 and argument[1] its
 * reference, for each display change, and holds the next one until a
 * client acknowledges it. As XNU's WindowServer answers IOFramebuffer's
 * connect change only once it has re-read the connection and the modes,
 * the callback keeps the reference and wakes the main loop the same way;
 * the main loop probes, lays the desktop out, and only then calls
 * drm_watch_acknowledge(). Changes that arrive meanwhile reach us as one
 * follow-up.
 */
static struct {
	IONotificationPortRef	port;
	dispatch_queue_t	q;
	io_iterator_t		it;
	io_object_t		note;
	io_service_t		svc;	/* the card's IOFramebuffer, retained */
	char			path[64];
	int			pipe[2];
	_Atomic uint64_t	ack_ref; /* outstanding connect change */
	atomic_bool		ack_due;
} dw = { .pipe = { -1, -1 } };

/*
 * IOServiceAcknowledgeNotification, looked up at run time: a libIOKit from
 * before nextbsd-userland#795 has none, and then nothing is acknowledged,
 * as before. (A weak reference doesn't do: linking against such a
 * libIOKit resolves it to NULL for good.)
 */
typedef kern_return_t (*ws_ack_fn)(io_service_t, uint64_t);

static ws_ack_fn
ws_ack_lookup(void)
{
	static ws_ack_fn fn;
	static bool looked;

	if (!looked) {
		fn = (ws_ack_fn)dlsym(RTLD_DEFAULT,
		    "IOServiceAcknowledgeNotification");
		looked = true;
	}
	return fn;
}

static void
dw_interest(void *refcon, io_service_t svc, natural_t type, void *arg)
{
	IOServiceInterestMessageArgument *a = arg;

	(void)refcon;
	(void)svc;
	if (type == kIOMessageServiceIsSuspended && a != NULL &&
	    a->argument[0] == 1) {
		atomic_store(&dw.ack_ref, a->argument[1]);
		atomic_store(&dw.ack_due, true);
		(void)write(dw.pipe[1], "h", 1);
	} else if (type == kIOMessageServicePropertyChange)
		(void)write(dw.pipe[1], "h", 1);
}

/*
 * Called by the main loop once it has probed the connectors after a
 * change: acknowledge the IOFramebuffer's outstanding connect change, if
 * there is one, so the kernel can send the next.
 */
void
drm_watch_acknowledge(void)
{
	ws_ack_fn ack;
	kern_return_t kr;
	uint64_t ref;

	if (!atomic_exchange(&dw.ack_due, false))
		return;
	ref = atomic_load(&dw.ack_ref);
	if (dw.svc == IO_OBJECT_NULL || (ack = ws_ack_lookup()) == NULL)
		return;
	kr = ack(dw.svc, ref);
	if (kr != KERN_SUCCESS)
		ws_warn("%s: acknowledging connect change %llu: 0x%x",
		    dw.path, (unsigned long long)ref, (unsigned)kr);
	else
		ws_debug("%s: acknowledged connect change %llu", dw.path,
		    (unsigned long long)ref);
}

static void
dw_matched(void *refcon, io_iterator_t it)
{
	io_object_t svc;
	char path[64];

	(void)refcon;
	while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		if (dw.note == IO_OBJECT_NULL &&
		    fb_devnode(svc, path, sizeof(path)) &&
		    strcmp(path, dw.path) == 0 &&
		    IOServiceAddInterestNotification(dw.port, svc,
		    kIOGeneralInterest, dw_interest, NULL, &dw.note) !=
		    KERN_SUCCESS)
			dw.note = IO_OBJECT_NULL;
		else if (dw.note != IO_OBJECT_NULL &&
		    dw.svc == IO_OBJECT_NULL) {
			IOObjectRetain(svc);
			dw.svc = svc;
		}
		IOObjectRelease(svc);
	}
}

static void
dw_arm(void *ctx)
{
	(void)ctx;
	dw_matched(NULL, dw.it);
}

/*
 * Start following the connectors of the card at path. Returns the file
 * descriptor the main loop watches for reading, or -1.
 */
int
drm_watch_start(const char *path)
{
	kern_return_t kr;

	if (pipe2(dw.pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
		dw.pipe[0] = dw.pipe[1] = -1;
		return -1;
	}
	strlcpy(dw.path, path, sizeof(dw.path));
	dw.q = dispatch_queue_create("org.nextbsd.windowserver.hotplug",
	    NULL);
	dw.port = IONotificationPortCreate(kIOMainPortDefault);
	if (dw.q == NULL || dw.port == NULL)
		goto fail;
	IONotificationPortSetDispatchQueue(dw.port, dw.q);
	kr = IOServiceAddMatchingNotification(dw.port,
	    kIOFirstMatchNotification, IOServiceMatching(FB_CLASS),
	    dw_matched, NULL, &dw.it);
	if (kr != KERN_SUCCESS)
		goto fail;
	dispatch_sync_f(dw.q, NULL, dw_arm);
	if (dw.note == IO_OBJECT_NULL) {
		ws_warn("%s: no IOFramebuffer to follow", path);
		goto fail;
	}
	return dw.pipe[0];
fail:
	drm_watch_stop();
	return -1;
}

/* Called from the main loop when the pipe is readable. */
void
drm_watch_drain(void)
{
	char buf[64];

	while (read(dw.pipe[0], buf, sizeof(buf)) > 0)
		;
}

static void
dw_disarm(void *ctx)
{
	(void)ctx;
	if (dw.note != IO_OBJECT_NULL)
		IOObjectRelease(dw.note);
	dw.note = IO_OBJECT_NULL;
	if (dw.svc != IO_OBJECT_NULL)
		IOObjectRelease(dw.svc);
	dw.svc = IO_OBJECT_NULL;
	atomic_store(&dw.ack_due, false);
	if (dw.it != IO_OBJECT_NULL)
		IOObjectRelease(dw.it);
	dw.it = IO_OBJECT_NULL;
}

void
drm_watch_stop(void)
{
	if (dw.q != NULL)
		dispatch_sync_f(dw.q, NULL, dw_disarm);
	if (dw.port != NULL)
		IONotificationPortDestroy(dw.port);
	dw.port = NULL;
	if (dw.q != NULL)
		dispatch_release(dw.q);
	dw.q = NULL;
	if (dw.pipe[0] >= 0)
		close(dw.pipe[0]);
	if (dw.pipe[1] >= 0)
		close(dw.pipe[1]);
	dw.pipe[0] = dw.pipe[1] = -1;
}
