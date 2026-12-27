/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Waiting for the display, the XNU way (nextbsd/nextbsd#1059).
 *
 * At boot launchd starts WindowServer before kextd has loaded the GPU kext
 * (VideoCore6KMS on a Pi 500+ comes about 10 s later). WindowServer must
 * not take the VT before there is a display to draw on: taking it and then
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
 * when set) is the one. Until then the main thread sleeps on a semaphore
 * and the kernel's Mach message wakes it: no polling, no timeout. The
 * splash and its spinner stay on screen meanwhile.
 */

#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "server.h"

#define	FB_CLASS	"IOFramebuffer"
#define	FB_DEVNODE_KEY	"org.nextbsd.DevNode"
#define	FB_MAX		16

static struct {
	struct ws_server	*srv;
	dispatch_semaphore_t	ready;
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
	dispatch_semaphore_signal(fw.ready);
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

	while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		/* Interest first, so a connect after the check isn't missed. */
		if (!fw.found && fw.nnotes < FB_MAX &&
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

/*
 * Sleep until a display device with a connected display exists (the one
 * drm_open() then picks), and return 0. -1 if the IORegistry can't be
 * watched (a kernel without /dev/ioregistry).
 */
int
drm_wait(struct ws_server *srv)
{
	struct fb_arm a = { NULL, IO_OBJECT_NULL };
	dispatch_queue_t q;
	struct timespec t0, t1;
	kern_return_t kr;
	long ms;
	int fd;

	fd = open("/dev/ioregistry", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		ws_err("no /dev/ioregistry: can't wait for a display");
		return -1;
	}
	close(fd);

	memset(&fw, 0, sizeof(fw));
	fw.srv = srv;
	fw.ready = dispatch_semaphore_create(0);
	q = dispatch_queue_create("org.nextbsd.windowserver.fbwait", NULL);
	a.port = IONotificationPortCreate(kIOMainPortDefault);
	if (fw.ready == NULL || q == NULL || a.port == NULL) {
		ws_err("can't create an IOKit notification port");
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
		return -1;
	}
	dispatch_sync_f(q, &a, fb_arm);

	if (dispatch_semaphore_wait(fw.ready, DISPATCH_TIME_NOW) != 0) {
		ws_info("waiting for a display (IOFramebuffer)");
		dispatch_semaphore_wait(fw.ready, DISPATCH_TIME_FOREVER);
	}

	dispatch_sync_f(q, &a, fb_disarm);
	IONotificationPortDestroy(a.port);
	dispatch_release(q);

	clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_nsec - t0.tv_nsec) / 1000000;
	ws_info("%s: display ready after %ld ms", fw.path, ms);
	return 0;
}
