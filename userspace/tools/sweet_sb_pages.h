/*
 * sweet_sb_pages.h: smoother home-screen paging on iOS 26 for SpringBoard, included by sweet-mtlfail.c.
 *
 * Adapted from "SpringBoard: the home screen's pages without the swipe's extra work" (oosexgang/hakios-xnu-kernel
 * e85a4a8b, userland/userland/src/inject_sb.c), written there for iOS 27. SpringBoardHome drops a page's icon views as it
 * scrolls away and builds them again as it returns. iOS 26.6.2 has the same methods except
 * +[SBFolderView updateVisibleCellsPrefetchingNextIconIfPossible:defaultContentVisibility:prefetchingContext:]; here the
 * folder's visibility comes from -[SBFolderView updateIconListIndexAndVisibility:] instead.
 *
 * /var/local/sweet-sb-pages holds a sum, read once when SpringBoard starts (no file = 0 = nothing changed):
 *   1  icon views of the home-screen pages are made once and kept
 *   2  their content visibility stays "visible" through a swipe (needs 1)
 *   4  UIKit's focus updates do nothing in SpringBoard (keyboard/controller focus is lost there)
 *   8  meter: main run loop turns, every 5 s, to /var/tmp/sweet-sb-meter.log
 * A hook is only installed when the method exists with the expected argument types.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void log_line(const char *fmt, const char *a, uint64_t b, uint64_t c, const char *d);

typedef struct { unsigned long location, length; } sb_range;

static Class sb_root_folder, sb_icon_view;
static id sb_every_cell;
static SEL sb_icon_location, sb_content_visibility, sb_custom_controller;
/* the visibility the page or folder being updated has itself; -1 outside such an update (main thread only) */
static long sb_updating = -1;

static void (*sb_orig_cells)(id, SEL, long, id, id);
static void (*sb_orig_idle)(id, SEL, uint64_t);
static void (*sb_orig_folder_update)(id, SEL, BOOL);
static void (*sb_orig_list_update)(id, SEL);
static void (*sb_orig_list_visibility)(id, SEL, long);
static void (*sb_orig_icon_visibility)(id, SEL, long);
static long (*sb_orig_effective)(id, SEL);

/* types: return type, then the arguments after self and _cmd ("vq@@"); 'q' also accepts 'Q' */
static Method
sb_method(Class c, const char *name, const char *types)
{
	Method m = c ? class_getInstanceMethod(c, sel_registerName(name)) : NULL;
	char got[64];

	if (!m || method_getNumberOfArguments(m) != strlen(types) + 1) {
		log_line("pid %d: sb-pages: %s not usable (%llu %llu) %s\n", name, 0, 0, m ? "argument count" : "not found");
		return NULL;
	}
	for (unsigned i = 0; types[i]; i++) {
		if (i == 0)
			method_getReturnType(m, got, sizeof(got));
		else
			method_getArgumentType(m, i + 1, got, sizeof(got));
		if (got[0] != types[i] && !(types[i] == 'q' && got[0] == 'Q') && !(types[i] == 'Q' && got[0] == 'q')) {
			log_line("pid %d: sb-pages: %s not usable (%llu %llu) type %s\n", name, i, 0, got);
			return NULL;
		}
	}
	return m;
}

static long
sb_visibility_of(id object)
{
	return ((long (*)(id, SEL))objc_msgSend)(object, sb_content_visibility);
}

static bool
sb_is_root_folder(id self)
{
	for (Class c = object_getClass(self); c; c = class_getSuperclass(c))
		if (c == sb_root_folder)
			return true;
	return false;
}

static bool
sb_is_home_page(id list)
{
	CFTypeRef where = (CFTypeRef)((id (*)(id, SEL))objc_msgSend)(list, sb_icon_location);

	return where && CFGetTypeID(where) == CFStringGetTypeID() && CFEqual(where, CFSTR("SBIconLocationRoot"));
}

static void
sb_cells(id self, SEL cmd, long cells, id visible, id prefetched)
{
	sb_orig_cells(self, cmd, cells, visible, sb_is_home_page(self) ? sb_every_cell : prefetched);
}

static void
sb_idle(id self, SEL cmd, uint64_t deadline)
{
	/* nothing is left to prefetch on the home screen's own pages */
	if (!sb_is_root_folder(self))
		sb_orig_idle(self, cmd, deadline);
}

static void
sb_folder_update(id self, SEL cmd, BOOL flag)
{
	long saved = sb_updating;

	sb_updating = sb_is_root_folder(self) ? sb_visibility_of(self) : -1;
	sb_orig_folder_update(self, cmd, flag);
	sb_updating = saved;
}

static void
sb_list_update(id self, SEL cmd)
{
	long saved = sb_updating;

	sb_updating = sb_is_home_page(self) ? sb_visibility_of(self) : -1;
	sb_orig_list_update(self, cmd);
	sb_updating = saved;
}

/* SBHContentVisibility: 0 visible, 1 obscured, 2 hidden, 3 visible while transitioning */
static void
sb_list_visibility(id self, SEL cmd, long v)
{
	sb_orig_list_visibility(self, cmd, sb_updating == 0 && (v == 1 || v == 2) ? 0 : v);
}

static void
sb_icon_visibility(id self, SEL cmd, long v)
{
	if ((sb_updating == 0 && (v == 1 || v == 2)) || (v == 3 && object_getClass(self) == sb_icon_view))
		v = 0;
	sb_orig_icon_visibility(self, cmd, v);
}

/* a widget on a page out of view is paused, not obscured, or its controller reappears at each swipe back */
static long
sb_effective(id self, SEL cmd)
{
	long v = sb_orig_effective(self, cmd);

	if (v == 1 && object_getClass(self) == sb_icon_view && sb_visibility_of(self) == 0 &&
	    ((id (*)(id, SEL))objc_msgSend)(self, sb_custom_controller))
		v = 0;
	return v;
}

static void
sb_keep_views(bool keep_visible)
{
	Class folder = objc_getClass("SBFolderView"), list = objc_getClass("SBIconListView"), set = objc_getClass("NSIndexSet");

	sb_root_folder = objc_getClass("SBRootFolderView");
	sb_icon_view = objc_getClass("SBIconView");
	sb_icon_location = sel_registerName("iconLocation");
	sb_content_visibility = sel_registerName("contentVisibility");
	sb_custom_controller = sel_registerName("customIconImageViewController");

	Method cells = sb_method(list, "setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:", "vq@@");
	Method idle = sb_method(folder, "_updateCycleIdleUntil:", "vQ");
	Method where = sb_method(list, "iconLocation", "@");
	if (!cells || !idle || !where || !set || !sb_root_folder || !sb_icon_view)
		return;
	sb_every_cell = ((id (*)(id, SEL, sb_range))objc_msgSend)((id)set, sel_registerName("indexSetWithIndexesInRange:"), (sb_range){0, 64});
	CFRetain((CFTypeRef)sb_every_cell);
	sb_orig_cells = (void (*)(id, SEL, long, id, id))method_getImplementation(cells);
	method_setImplementation(cells, (IMP)sb_cells);
	sb_orig_idle = (void (*)(id, SEL, uint64_t))method_getImplementation(idle);
	method_setImplementation(idle, (IMP)sb_idle);
	log_line("pid %d: %s (%llu %llu) %s\n", "sb-pages", 1, 0, "icon views kept");
	if (!keep_visible)
		return;

	Method folder_update = sb_method(folder, "updateIconListIndexAndVisibility:", "vB");
	Method list_update = sb_method(list, "updateIconViewVisibility", "v");
	Method list_visibility = sb_method(list, "setContentVisibility:", "vq");
	Method icon_visibility = sb_method(sb_icon_view, "setContentVisibility:", "vq");
	if (!folder_update || !list_update || !list_visibility || !icon_visibility || !sb_method(folder, "contentVisibility", "q") ||
	    !sb_method(list, "contentVisibility", "q") || !sb_method(sb_icon_view, "contentVisibility", "q"))
		return;
	sb_orig_folder_update = (void (*)(id, SEL, BOOL))method_getImplementation(folder_update);
	sb_orig_list_update = (void (*)(id, SEL))method_getImplementation(list_update);
	sb_orig_list_visibility = (void (*)(id, SEL, long))method_getImplementation(list_visibility);
	sb_orig_icon_visibility = (void (*)(id, SEL, long))method_getImplementation(icon_visibility);
	method_setImplementation(folder_update, (IMP)sb_folder_update);
	method_setImplementation(list_update, (IMP)sb_list_update);
	method_setImplementation(list_visibility, (IMP)sb_list_visibility);
	method_setImplementation(icon_visibility, (IMP)sb_icon_visibility);
	Method effective = sb_method(sb_icon_view, "effectiveContentVisibility", "q");
	if (effective && sb_method(sb_icon_view, "customIconImageViewController", "@")) {
		sb_orig_effective = (long (*)(id, SEL))method_getImplementation(effective);
		method_setImplementation(effective, (IMP)sb_effective);
	}
	log_line("pid %d: %s (%llu %llu) %s\n", "sb-pages", 2, 0, "visibility kept through swipes");
}

static void
sb_nothing(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
}

static void
sb_focus_off(void)
{
	Class focus = objc_getClass("UIFocusSystem");
	const char *names[] = {"updateFocusIfNeeded", "_updateFocusUpdateThrottle", NULL};

	for (int i = 0; names[i]; i++) {
		Method m = sb_method(focus, names[i], "v");
		if (m) {
			method_setImplementation(m, (IMP)sb_nothing);
			log_line("pid %d: %s (%llu %llu) %s\n", names[i], 4, 0, "does nothing");
		}
	}
}

/* Meter: a "turn" is the main thread's work between two waits. One longer than a 60 Hz frame can drop frames. */
static struct { unsigned n, over17, over20, over33, over50; double sum, late, max; } sb_m;
static double sb_ms_per_tick;
static long sb_mode;
static uint64_t sb_turn_start, sb_window_start;

static void
sb_turn(CFRunLoopObserverRef o, CFRunLoopActivity a, void *info)
{
	(void)o;
	(void)info;
	uint64_t now = mach_absolute_time();

	if (a == kCFRunLoopAfterWaiting) {
		sb_turn_start = now;
		return;
	}
	if (!sb_turn_start)
		return;
	double ms = (double)(now - sb_turn_start) * sb_ms_per_tick;
	sb_turn_start = 0;
	sb_m.n++;
	sb_m.sum += ms;
	sb_m.over17 += ms > 16.7;
	sb_m.over20 += ms > 20;
	sb_m.over33 += ms > 33.3;
	sb_m.over50 += ms > 50;
	if (ms > 20)
		sb_m.late += ms;
	if (ms > sb_m.max)
		sb_m.max = ms;
	double window = (double)(now - sb_window_start) * sb_ms_per_tick;
	if (window < 5000)
		return;
	FILE *f = fopen("/var/tmp/sweet-sb-meter.log", "a");
	if (f) {
		fprintf(f, "mode=%ld t_ms=%.0f win_ms=%.0f turns=%u busy_ms=%.0f over17=%u over20=%u over33=%u over50=%u late_ms=%.0f max_ms=%.1f\n",
		    sb_mode, (double)now * sb_ms_per_tick, window, sb_m.n, sb_m.sum, sb_m.over17, sb_m.over20, sb_m.over33, sb_m.over50,
		    sb_m.late, sb_m.max);
		fclose(f);
	}
	memset(&sb_m, 0, sizeof(sb_m));
	sb_window_start = now;
}

static void
sb_meter(void)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	sb_ms_per_tick = (double)tb.numer / tb.denom / 1e6;
	sb_window_start = mach_absolute_time();
	/* last before waiting, so that Core Animation's commit counts in the turn */
	CFRunLoopObserverRef end = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, LONG_MAX, sb_turn, NULL);
	CFRunLoopObserverRef start = CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, LONG_MIN, sb_turn, NULL);
	CFRunLoopAddObserver(CFRunLoopGetMain(), end, kCFRunLoopCommonModes);
	CFRunLoopAddObserver(CFRunLoopGetMain(), start, kCFRunLoopCommonModes);
	log_line("pid %d: %s (%llu %llu) %s\n", "sb-meter", 8, 0, "on");
}

static void
install_sb_pages(void)
{
	FILE *f = fopen("/var/local/sweet-sb-pages", "r");
	long mode = 0;

	if (!f)
		return;
	if (fscanf(f, "%ld", &mode) != 1)
		mode = 0;
	fclose(f);
	sb_mode = mode;
	if (mode & 1)
		sb_keep_views((mode & 2) != 0);
	if (mode & 4)
		sb_focus_off();
	if (mode & 8)
		sb_meter();
}
