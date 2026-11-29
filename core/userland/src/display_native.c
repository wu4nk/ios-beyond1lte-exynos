/* Opt-in S9+ native pixel canvas. Keep the existing apparent UI size while
 * extending the logical width for the full 1440 x 2960 panel. The earlier
 * padded 1368 x 2960 experiment remains supported for reproducible comparisons.
 */
#include <CoreGraphics/CGGeometry.h>
#include <CoreGraphics/CGImage.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static id (*original_init)(id, SEL, uint64_t, uint64_t, uint64_t, double, double, long, long, long, BOOL, long);
static CGSize (*original_size)(id, SEL);
static SEL width_selector, height_selector;
static CGRect (*original_bounds)(id, SEL), (*original_private_bounds)(id, SEL);
static CGImageRef (*original_raster)(id, SEL, double, CGSize);
static Class (*original_status_provider)(id, SEL, id, id);
static Class flat_status_provider;
typedef struct { double top, leading, bottom, trailing; } NativeDirectionalInsets;
static NativeDirectionalInsets (*original_status_insets)(id, SEL);
static BOOL full_panel_profile;
static BOOL integral_point_grid;
static double canvas_height = 2960.0;
static void (*original_keyboard_layout)(id, SEL);
static void (*original_emoji_layout)(id, SEL);
static void (*previous_uncaught_exception)(id);
static SEL bounds_selector, private_bounds_selector, current_mode_selector, mode_size_selector;
static unsigned raster_calls, bounds_calls, mode_calls, status_calls, keyboard_calls;
static unsigned keyboard_tree_calls, emoji_calls;

static void
say(const char *format, ...)
{
	char line[1200];
	va_list list;
	va_start(list, format);
	int length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (length <= 0) return;
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line)-1);
		close(fd);
	}
}

static BOOL
supported_pixels(double width, double height)
{
	if (canvas_height == 2220)
		return full_panel_profile && width == 1080 && height == 2220;
	if (canvas_height == 2442)
		return full_panel_profile && width == 1188 && height == 2442;
	if (canvas_height == 2508)      /* the Galaxy S10's 1440 x 3040 panel (9:19): 1188 x 2508, enlarged 1.2121 both ways */
		return full_panel_profile && width == 1188 && height == 2508;
	return (width == 1368 || width == 1440) && height == 2960;
}

static BOOL
native_mode(id object)
{
	uint64_t width = ((uint64_t (*)(id, SEL))objc_msgSend)(object, width_selector);
	return supported_pixels(width, ((uint64_t (*)(id, SEL))objc_msgSend)(object, height_selector));
}

static double
logical_width(double pixels)
{
	return (pixels == 1440 || pixels == 1080 || pixels == 1188) ? (integral_point_grid ? 396.0 : pixels * 812.0 / canvas_height) : 375.0;
}

/* three pixels a point on the integral grid: 396 x 814 on the S9+'s 1188 x 2442, 396 x 836 on the S10's 1188 x 2508 */
static double logical_height(void) { return integral_point_grid ? (canvas_height == 2508 ? 836.0 : 814.0) : 812.0; }
static double native_density(void) { return canvas_height / logical_height(); }

#include "keyboard_native.inc"

static id
native_init(id self, SEL command, uint64_t width, uint64_t height, uint64_t preferred,
    double override, double refresh, long gamut, long hdr, long rotation, BOOL virtual_mode, long validity)
{
	if (supported_pixels(width, height)) {
		preferred = 3;  /* retain the existing artwork family */
		override = native_density();
		if (__atomic_fetch_add(&mode_calls, 1, __ATOMIC_RELAXED) < 2)
			say("fb_nativeui: %s: mode %llux%llu, layout %.9f x %.9f points, density %.9f\n",
			    getprogname(), (unsigned long long)width, (unsigned long long)height,
			    logical_width((double)width), logical_height(), override);
	}
	return original_init(self, command, width, height, preferred, override, refresh,
	    gamut, hdr, rotation, virtual_mode, validity);
}

static CGSize
native_size(id self, SEL command)
{
	CGSize result = original_size(self, command);
	if (native_mode(self)) {
		double points = logical_width((double)((uint64_t (*)(id, SEL))objc_msgSend)(self, width_selector));
		return result.width > result.height ? (CGSize){logical_height(), points} : (CGSize){points, logical_height()};
	}
	return result;
}

static CGRect
native_bounds(id self, SEL command)
{
	CGRect result = command == private_bounds_selector ? original_private_bounds(self, command) : original_bounds(self, command);
	id mode = ((id (*)(id, SEL))objc_msgSend)(self, current_mode_selector);
	if (mode != nil) {
		CGSize pixels = ((CGSize (*)(id, SEL))objc_msgSend)(mode, mode_size_selector);
		double short_side = fmin(pixels.width, pixels.height), long_side = fmax(pixels.width, pixels.height);
		if (supported_pixels(short_side, long_side)) {
			double points = logical_width(short_side);
			result.size = result.size.width > result.size.height ? (CGSize){logical_height(), points} : (CGSize){points, logical_height()};
			if (__atomic_fetch_add(&bounds_calls, 1, __ATOMIC_RELAXED) < 4)
				say("fb_nativeui: %s: UIScreen %s = %.9f x %.9f points\n", getprogname(),
				    sel_getName(command), result.size.width, result.size.height);
		}
	}
	return result;
}

static CGImageRef
native_vector_raster(id self, SEL command, double scale, CGSize target)
{
	CGSize requested = target;
	/* This firmware's CoreUI truncates pixel width and pixel width * bytes/pixel
	 * separately when creating its bitmap. A fractional width can therefore give
	 * an RGBA stride that is not divisible by four. Round the pixel dimensions,
	 * retaining the display density and UIKit's point-space layout. The small
	 * positive bias prevents division/multiplication rounding just below an integer
	 * before CoreUI's truncating conversions (fcvtzu at 0x19ee54c3c/4c).
	 */
	if ((fabs(scale - 2960.0/812.0) < 0.000001 || fabs(scale - 2960.0/814.0) < 0.000001 ||
	    fabs(scale - native_density()) < 0.000001) && isfinite(target.width) &&
	    isfinite(target.height) && target.width > 0 && target.height > 0) {
		target.width = (ceil(target.width * scale) + 0.000001) / scale;
		target.height = (ceil(target.height * scale) + 0.000001) / scale;
	}
	if (__atomic_fetch_add(&raster_calls, 1, __ATOMIC_RELAXED) < 8) {
		say("fb_nativeui: %s: vector raster scale %.9f target %.9f x %.9f -> %.9f x %.9f\n",
		    getprogname(), scale, requested.width, requested.height, target.width, target.height);
	}
	return original_raster(self, command, scale, target);
}

static Class
native_status_provider(id self, SEL command, id screen, id info)
{
	if (screen && flat_status_provider) {
		id mode = ((id (*)(id, SEL))objc_msgSend)(screen, current_mode_selector);
		if (mode) {
			CGSize pixels = ((CGSize (*)(id, SEL))objc_msgSend)(mode, mode_size_selector);
			if (full_panel_profile && supported_pixels(fmin(pixels.width, pixels.height), fmax(pixels.width, pixels.height))) {
				if (__atomic_fetch_add(&status_calls, 1, __ATOMIC_RELAXED) < 2)
					say("fb_nativeui: %s: flat-panel status bar provider %s\n", getprogname(), class_getName(flat_status_provider));
				return flat_status_provider;
			}
		}
	}
	return original_status_provider(self, command, screen, info);
}

static NativeDirectionalInsets
native_status_insets(id self, SEL command)
{
	NativeDirectionalInsets result = original_status_insets(self, command);
	if (full_panel_profile) {
		/* Keep carrier and battery clear of the S9+'s curved top corners. */
		result.leading = fmax(result.leading, 18.0);
		result.trailing = fmax(result.trailing, 18.0);
		/*
		 * The Galaxy S10's front camera is a hole in the panel's top right, about 90 to 190 of its 1440 pixels from the
		 * right edge: 25 to 52 points of the 396. The battery and the clock's side are kept left of it.
		 */
		if (canvas_height == 2508)
			result.trailing = fmax(result.trailing, 58.0);
	}
	return result;
}

static void native_uncaught_exception(id exception)
{
	id name = ((id (*)(id, SEL))objc_msgSend)(exception, sel_registerName("name"));
	id reason = ((id (*)(id, SEL))objc_msgSend)(exception, sel_registerName("reason"));
	const char *name_text = name ? ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : "?";
	const char *reason_text = reason ? ((const char *(*)(id, SEL))objc_msgSend)(reason, sel_registerName("UTF8String")) : "?";
	say("fb_nativeui: %s: uncaught exception %s\n", getprogname(), name_text ? name_text : "?");
	say("fb_nativeui: %s: uncaught reason %s\n", getprogname(), reason_text ? reason_text : "?");
	if (previous_uncaught_exception) previous_uncaught_exception(exception);
}

static void native_emoji_layout(id self, SEL command)
{
	unsigned count = __atomic_fetch_add(&emoji_calls, 1, __ATOMIC_RELAXED);
	if (count < 16) {
		CGRect frame = ((CGRect (*)(id, SEL))objc_msgSend)(self, sel_registerName("frame"));
		CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(self, bounds_selector);
		CGSize content = ((CGSize (*)(id, SEL))objc_msgSend)(self, sel_registerName("contentSize"));
		double scale = ((double (*)(id, SEL))objc_msgSend)(self, sel_registerName("_currentScreenScale"));
		say("fb_nativeui: %s: emoji layout %u frame %.6f,%.6f %.6fx%.6f bounds %.6f,%.6f %.6fx%.6f content %.6fx%.6f scale %.9f\n",
		    getprogname(), count, frame.origin.x, frame.origin.y, frame.size.width, frame.size.height,
		    bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height, content.width, content.height, scale);
	}
	original_emoji_layout(self, command);
}

static void
native_keyboard_layout(id self, SEL command)
{
	original_keyboard_layout(self, command);
	id parent = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("superview"));
	if (!parent) return;
	CGRect frame = ((CGRect (*)(id, SEL))objc_msgSend)(self, sel_registerName("frame"));
	CGRect host = ((CGRect (*)(id, SEL))objc_msgSend)(parent, sel_registerName("bounds"));
	if (frame.size.height > 100 && __atomic_fetch_add(&keyboard_calls, 1, __ATOMIC_RELAXED) < 16)
		say("fb_nativeui: %s: keyboard %s frame (%.3f,%.3f) %.3fx%.3f host %.3fx%.3f\n",
		    getprogname(), object_getClassName(self), frame.origin.x, frame.origin.y,
		    frame.size.width, frame.size.height, host.size.width, host.size.height);
	if (frame.size.height > 100 && __atomic_fetch_add(&keyboard_tree_calls, 1, __ATOMIC_RELAXED) < 2) {
		id node = self;
		for (unsigned depth = 0; node && depth < 6; ++depth) {
			CGRect f = ((CGRect (*)(id, SEL))objc_msgSend)(node, sel_registerName("frame"));
			CGRect b = ((CGRect (*)(id, SEL))objc_msgSend)(node, bounds_selector);
			say("fb_nativeui: %s: keyboard ancestor %u %s frame %.3f,%.3f %.3fx%.3f bounds %.3f,%.3f %.3fx%.3f\n",
			    getprogname(), depth, object_getClassName(node), f.origin.x, f.origin.y, f.size.width, f.size.height,
			    b.origin.x, b.origin.y, b.size.width, b.size.height);
			node = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("superview"));
		}
	}
}

/*
 * Boot-arg sb_trailing=N (1 to 120): the status bar's trailing region (signal, Wi-Fi, battery) drawn N points further
 * left, whatever the display's size: on the Galaxy S10 its front camera is a hole in the panel's top right, about 23
 * to 49 points of the iPhone's 375 from the right edge, where the battery is. The region keeps its layout; after each
 * of the status bar's layouts its view is given a translation (which a layout does not touch). In every program this
 * library is inserted into (build.sh INJECT): SpringBoard's status bar and an application's own.
 */
typedef struct { double a, b, c, d, tx, ty; } StatusTransform;
static double status_trailing_shift;
static void (*original_status_layout)(id, SEL);
static unsigned status_shift_calls;

/*
 * The views on the right half of the status bar, the highest of them that lie wholly there (the trailing region's
 * items: signal, Wi-Fi, battery; found by where they are, not by UIKit's private names, which are not the same in every
 * release), each given the translation; a view across the middle is looked into. Its own translation is taken off its
 * frame first: the test is the same however often it runs.
 */
/* the views moved, and the centre each was given: one found there still is moved already, one elsewhere was laid out */
static struct { id view; double x, y; } moved_views[32];

static bool
moved_already(id view, CGPoint c)
{
	for (unsigned i = 0; i < 32; i++)
		if (moved_views[i].view == view)
			return moved_views[i].x == c.x && moved_views[i].y == c.y;
	return false;
}

static void
remember_moved(id view, CGPoint c)
{
	unsigned slot = 0;
	for (unsigned i = 0; i < 32; i++) {
		if (moved_views[i].view == view || moved_views[i].view == NULL) {
			slot = i;
			break;
		}
		slot = (unsigned)(((uintptr_t)view >> 4) % 32);
	}
	moved_views[slot].view = view;
	moved_views[slot].x = c.x;
	moved_views[slot].y = c.y;
}

/* (sb_trailing's log: a moved item, what is above it up to the bar, what could hide it: masks, clipping, alpha) */
static void
describe_status_item(id item, id bar)
{
	for (id node = item; node; node = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("superview"))) {
		CGRect f = ((CGRect (*)(id, SEL))objc_msgSend)(node, sel_registerName("frame"));
		CGRect w = ((CGRect (*)(id, SEL, CGRect, id))objc_msgSend)(node, sel_registerName("convertRect:toView:"),
		    ((CGRect (*)(id, SEL))objc_msgSend)(node, sel_registerName("bounds")), bar);
		id layer = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("layer"));
		id mask = layer ? ((id (*)(id, SEL))objc_msgSend)(layer, sel_registerName("mask")) : NULL;
		CGRect mf = mask ? ((CGRect (*)(id, SEL))objc_msgSend)(mask, sel_registerName("frame")) : (CGRect){{0, 0}, {0, 0}};
		id mask_view = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("maskView"));
		say("sb_trailing: %s:   %s frame %.0f,%.0f %.0fx%.0f, in the bar %.0f..%.0f; alpha %.2f%s%s%s%s mask %s %.0f,%.0f "
		    "%.0fx%.0f%s\n", getprogname(), object_getClassName(node), f.origin.x, f.origin.y, f.size.width,
		    f.size.height, w.origin.x, w.origin.x + w.size.width,
		    ((double (*)(id, SEL))objc_msgSend)(node, sel_registerName("alpha")),
		    ((BOOL (*)(id, SEL))objc_msgSend)(node, sel_registerName("isHidden")) ? " HIDDEN" : "",
		    ((BOOL (*)(id, SEL))objc_msgSend)(node, sel_registerName("clipsToBounds")) ? " clips" : "",
		    layer && ((BOOL (*)(id, SEL))objc_msgSend)(layer, sel_registerName("masksToBounds")) ? " masksToBounds" : "",
		    mask_view ? " has a maskView" : "", mask ? object_getClassName(mask) : "none", mf.origin.x, mf.origin.y,
		    mf.size.width, mf.size.height, node == bar ? " (the bar)" : "");
		if (node == bar) break;
	}
}

static unsigned
shift_right_half(id view, id bar, double width, unsigned depth, char *names, size_t room)
{
	SEL transform_get = sel_registerName("transform"), transform_set = sel_registerName("setTransform:");
	id subviews = ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("subviews"));
	unsigned long count = subviews ? ((unsigned long (*)(id, SEL))objc_msgSend)(subviews, sel_registerName("count")) : 0;
	unsigned moved = 0;

	for (unsigned long i = 0; i < count && i < 64; i++) {
		id sub = ((id (*)(id, SEL, unsigned long))objc_msgSend)(subviews, sel_registerName("objectAtIndex:"), i);
		CGRect f = ((CGRect (*)(id, SEL))objc_msgSend)(sub, sel_registerName("frame"));
		StatusTransform t = ((StatusTransform (*)(id, SEL))objc_msgSend)(sub, transform_get);
		CGPoint c = ((CGPoint (*)(id, SEL))objc_msgSend)(sub, sel_registerName("center"));
		bool already = moved_already(sub, c);
		if (already)
			f.origin.x += status_trailing_shift;     /* (this one moved already: where it was laid out) */
		CGRect r = ((CGRect (*)(id, SEL, CGRect, id))objc_msgSend)(view, sel_registerName("convertRect:toView:"), f, bar);
		if (f.size.width <= 0 || f.size.height <= 0) continue;
		/* (a plain UIView here is a region's container or mask: moved, it takes what it shows with it, or hides it) */
		bool plain = strcmp(object_getClassName(sub), "UIView") == 0;
		if (r.origin.x >= width * 0.5 && r.size.width < width * 0.5 && !plain) {
			/*
			 * its centre moved, not a transform: a transformed layer is not drawn by this port's render server
			 * (b1v026/27: the battery moved so, at x 291, alpha 1, no mask, shown nowhere). A layout puts the centre
			 * back; it is moved again after each.
			 */
			if (t.a != 1 || t.b != 0 || t.c != 0 || t.d != 1 || t.tx != 0 || t.ty != 0) {
				StatusTransform identity = { 1, 0, 0, 1, 0, 0 };
				if (t.tx == -status_trailing_shift)
					((void (*)(id, SEL, StatusTransform))objc_msgSend)(sub, transform_set, identity);
			}
			if (!already) {
				c.x -= status_trailing_shift;
				((void (*)(id, SEL, CGPoint))objc_msgSend)(sub, sel_registerName("setCenter:"), c);
				remember_moved(sub, c);
			}
			moved++;
			if (status_shift_calls < 2)
				describe_status_item(sub, bar);
			size_t used = strlen(names);
			if (used + 40 < room)
				snprintf(names + used, room - used, " %s@%.0f+%.0f in %s%s", object_getClassName(sub), r.origin.x,
				    r.size.width, object_getClassName(view),
				    ((BOOL (*)(id, SEL))objc_msgSend)(view, sel_registerName("clipsToBounds")) ? " (clips)" : "");
		} else if (r.origin.x + r.size.width > width * 0.5 && depth < 6) {
			moved += shift_right_half(sub, bar, width, depth + 1, names, room);
		}
	}
	return moved;
}

static void
shift_status_trailing(id bar)
{
	CGRect b = ((CGRect (*)(id, SEL))objc_msgSend)(bar, sel_registerName("bounds"));
	char names[900] = "";
	unsigned moved;

	if (b.size.width < 200) return;
	moved = shift_right_half(bar, bar, b.size.width, 0, names, sizeof(names));
	if (__atomic_fetch_add(&status_shift_calls, 1, __ATOMIC_RELAXED) < 4)
		say("sb_trailing: %s: status bar %s %.0fx%.0f: %u views moved %.0f points left:%s\n", getprogname(),
		    object_getClassName(bar), b.size.width, b.size.height, moved, status_trailing_shift, names);
}

static void
shifted_status_layout(id self, SEL command)
{
	original_status_layout(self, command);
	shift_status_trailing(self);
	/* (its items' own layouts come after this one, in the same pass: once more when they are done) */
	((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("retain"));
	dispatch_async(dispatch_get_main_queue(), ^{
		shift_status_trailing(self);
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
	});
}

static void
install_status_trailing_shift(const char *args)
{
	const char *arg = strstr(args, "sb_trailing=");
	if (arg == NULL || (arg != args && arg[-1] != ' ')) return;
	double shift = atof(arg + 12);
	say("sb_trailing: %s: asked for %.0f points\n", getprogname(), shift);
	if (!(shift >= 1 && shift <= 120)) return;
	if (dlopen("/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore", RTLD_NOW) == NULL) {
		say("sb_trailing: %s: UIKitCore does not open: %s\n", getprogname(), dlerror());
		return;
	}
	Class bar = objc_getClass("_UIStatusBar");
	SEL layout = sel_registerName("layoutSubviews");
	Method method = bar ? class_getInstanceMethod(bar, layout) : NULL;
	if (method == NULL || strcmp(method_getTypeEncoding(method), "v16@0:8") != 0) {
		say("sb_trailing: %s: no -[_UIStatusBar layoutSubviews] as expected: not moved\n", getprogname());
		return;
	}
	status_trailing_shift = shift;
	/* the class's own method (class_replaceMethod), so a subclass's call to super comes here once */
	original_status_layout = (void (*)(id, SEL))method_getImplementation(method);
	class_replaceMethod(bar, layout, (IMP)shifted_status_layout, "v16@0:8");
	say("sb_trailing: %s: -[_UIStatusBar layoutSubviews] hooked\n", getprogname());
}

__attribute__((constructor)) static void
install_native_display(void)
{
	char args[1024] = "";
	size_t size = sizeof(args)-1;
	say("fb_nativeui: %s: the display library is in\n", getprogname());
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		say("fb_nativeui: %s: kern.bootargs unreadable\n", getprogname());
		return;
	}
	install_status_trailing_shift(args);
	const char *arg = strstr(args, "fb_nativeui=");
	if (arg == NULL || (arg != args && arg[-1] != ' ') || (arg[12] != '1' && arg[12] != '2') ||
	    (arg[13] != '\0' && arg[13] != ' ')) return;
	const char *width_arg = strstr(args, "fbwidth=1440");
	full_panel_profile = width_arg && (width_arg == args || width_arg[-1] == ' ') &&
	    (width_arg[12] == '\0' || width_arg[12] == ' ');
	const char *fhd_width = strstr(args, "fbwidth=1080");
	const char *fhd_height = strstr(args, "fbheight=2220");
	if (fhd_width && (fhd_width == args || fhd_width[-1] == ' ') &&
	    (fhd_width[12] == '\0' || fhd_width[12] == ' ') &&
	    fhd_height && (fhd_height == args || fhd_height[-1] == ' ') &&
	    (fhd_height[13] == '\0' || fhd_height[13] == ' ')) {
		full_panel_profile = YES;
		canvas_height = 2220.0;
	}
	const char *integer_width = strstr(args, "fbwidth=1188");
	const char *integer_height = strstr(args, "fbheight=2442");
	const char *s10_height = strstr(args, "fbheight=2508");
	BOOL integer_width_ok = integer_width && (integer_width == args || integer_width[-1] == ' ') &&
	    (integer_width[12] == '\0' || integer_width[12] == ' ');
	if (integer_width_ok &&
	    integer_height && (integer_height == args || integer_height[-1] == ' ') &&
	    (integer_height[13] == '\0' || integer_height[13] == ' ')) {
		full_panel_profile = YES;
		canvas_height = 2442.0;
	}
	if (integer_width_ok && s10_height && (s10_height == args || s10_height[-1] == ' ') &&
	    (s10_height[13] == '\0' || s10_height[13] == ' ')) {
		full_panel_profile = YES;
		canvas_height = 2508.0;
	}
	integral_point_grid = full_panel_profile && arg[12] == '2';
	say("fb_nativeui: %s: constructor entered\n", getprogname());
	if (dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW) == NULL) {
		say("fb_nativeui: %s: FrontBoardServices unavailable\n", getprogname());
		return;
	}
	Class cls = objc_getClass("FBSDisplayMode");
	SEL init = sel_registerName("_initWithWidth:height:preferredScale:scaleOverride:refreshRate:gamut:hdr:rotation:virtual:validityCheck:");
	SEL get_size = sel_registerName("size");
	width_selector = sel_registerName("_caWidth");
	height_selector = sel_registerName("_caHeight");
	Method initializer = cls ? class_getInstanceMethod(cls, init) : NULL;
	Method dimensions = cls ? class_getInstanceMethod(cls, get_size) : NULL;
	Method width = cls ? class_getInstanceMethod(cls, width_selector) : NULL;
	Method height = cls ? class_getInstanceMethod(cls, height_selector) : NULL;
	if (initializer == NULL || dimensions == NULL || width == NULL || height == NULL ||
	    strcmp(method_getTypeEncoding(initializer), "@92@0:8Q16Q24Q32d40d48q56q64q72B80q84") != 0 ||
	    strcmp(method_getTypeEncoding(dimensions), "{CGSize=dd}16@0:8") != 0 ||
	    strcmp(method_getTypeEncoding(width), "Q16@0:8") != 0 || strcmp(method_getTypeEncoding(height), "Q16@0:8") != 0) {
		say("fb_nativeui: %s: unexpected display ABI; hooks not installed\n", getprogname());
		return;
	}
	original_size = (CGSize (*)(id, SEL))method_getImplementation(dimensions);
	original_init = (void *)method_getImplementation(initializer);
	method_setImplementation(dimensions, (IMP)native_size);
	method_setImplementation(initializer, (IMP)native_init);
	/* UIScreen derives bounds from pixels/scale rather than calling FBSDisplayMode.size.
	 * Override both entry points while leaving nativeBounds and the display scale intact.
	 * Only use UIKit if the host already loaded it. Linking UIKit into backboardd
	 * introduces a startup cycle before this constructor can run. */
	Class screen = objc_getClass("UIScreen");
	bounds_selector = sel_registerName("bounds");
	private_bounds_selector = sel_registerName("_bounds");
	current_mode_selector = sel_registerName("currentMode");
	mode_size_selector = sel_registerName("size");
	Method bounds = screen ? class_getInstanceMethod(screen, bounds_selector) : NULL;
	Method private_bounds = screen ? class_getInstanceMethod(screen, private_bounds_selector) : NULL;
	Method current_mode = screen ? class_getInstanceMethod(screen, current_mode_selector) : NULL;
	Class mode_class = objc_getClass("UIScreenMode");
	Method mode_size = mode_class ? class_getInstanceMethod(mode_class, mode_size_selector) : NULL;
	if (bounds && current_mode && mode_size &&
	    strcmp(method_getTypeEncoding(bounds), "{CGRect={CGPoint=dd}{CGSize=dd}}16@0:8") == 0 &&
	    strcmp(method_getTypeEncoding(mode_size), "{CGSize=dd}16@0:8") == 0) {
		original_bounds = (CGRect (*)(id, SEL))method_getImplementation(bounds);
		method_setImplementation(bounds, (IMP)native_bounds);
		if (private_bounds && strcmp(method_getTypeEncoding(private_bounds), method_getTypeEncoding(bounds)) == 0) {
			original_private_bounds = (CGRect (*)(id, SEL))method_getImplementation(private_bounds);
			method_setImplementation(private_bounds, (IMP)native_bounds);
		}
		say("fb_nativeui: %s: UIScreen point bounds hooks installed\n", getprogname());
	} else {
		say("fb_nativeui: %s: UIScreen bounds ABI unavailable\n", getprogname());
	}
	Class vector = objc_getClass("CUINamedVectorPDFImage");
	Method raster = vector ? class_getInstanceMethod(vector,
	    sel_registerName("rasterizeImageUsingScaleFactor:forTargetSize:")) : NULL;
	if (raster && strcmp(method_getTypeEncoding(raster), "^{CGImage=}40@0:8d16{CGSize=dd}24") == 0) {
		original_raster = (CGImageRef (*)(id, SEL, double, CGSize))method_getImplementation(raster);
		method_setImplementation(raster, (IMP)native_vector_raster);
		say("fb_nativeui: %s: CoreUI vector raster density hook installed\n", getprogname());
	}
	/* UIKit's preset status-bar selector rejects unlisted screen widths/scales
	 * and displays its red rdar:45025538 fallback. The S9+ has a flat, unnotched
	 * panel: select UIKit's adaptive legacy-phone layout for this exact mode.
	 * This changes the status bar's provider, never the screen geometry. */
	Class status = objc_getClass("_UIStatusBarVisualProvider_iOS");
	flat_status_provider = objc_getClass("_UIStatusBarVisualProvider_LegacyPhone");
	Method provider = status ? class_getClassMethod(status,
	    sel_registerName("visualProviderSubclassForScreen:visualProviderInfo:")) : NULL;
	if (provider && flat_status_provider &&
	    strcmp(method_getTypeEncoding(provider), "#32@0:8@16@24") == 0) {
		original_status_provider = (Class (*)(id, SEL, id, id))method_getImplementation(provider);
		method_setImplementation(provider, (IMP)native_status_provider);
		say("fb_nativeui: %s: full-panel status bar selection hook installed\n", getprogname());
	}
	Method insets = flat_status_provider ? class_getInstanceMethod(flat_status_provider, sel_registerName("edgeInsets")) : NULL;
	if (full_panel_profile && insets && strcmp(method_getTypeEncoding(insets), "{NSDirectionalEdgeInsets=dddd}16@0:8") == 0) {
		original_status_insets = (NativeDirectionalInsets (*)(id, SEL))method_getImplementation(insets);
		method_setImplementation(insets, (IMP)native_status_insets);
		say("fb_nativeui: %s: status bar horizontal insets at least 18 points\n", getprogname());
	}
	if (integral_point_grid) {
		Class keyboard = objc_getClass("UIKeyboardImpl");
		SEL layout = sel_registerName("layoutSubviews");
		Method key_method = keyboard ? class_getInstanceMethod(keyboard, layout) : NULL;
		if (key_method && strcmp(method_getTypeEncoding(key_method), "v16@0:8") == 0) {
			original_keyboard_layout = (void (*)(id, SEL))method_getImplementation(key_method);
			class_replaceMethod(keyboard, layout, (IMP)native_keyboard_layout, method_getTypeEncoding(key_method));
		}
		install_native_keyboard_sizes();
		if (strstr(args, " kbtrace=1") != NULL) install_native_keyboard_trace();
		Class emoji = objc_getClass("UIKeyboardEmojiCollectionView");
		Method emoji_layout = emoji ? class_getInstanceMethod(emoji, layout) : NULL;
		if (emoji_layout && strcmp(method_getTypeEncoding(emoji_layout), "v16@0:8") == 0) {
			original_emoji_layout = (void (*)(id, SEL))method_getImplementation(emoji_layout);
			class_replaceMethod(emoji, layout, (IMP)native_emoji_layout, method_getTypeEncoding(emoji_layout));
		}
		void (*(*get_handler)(void))(id) = dlsym(RTLD_DEFAULT, "NSGetUncaughtExceptionHandler");
		void (*set_handler)(void (*)(id)) = dlsym(RTLD_DEFAULT, "NSSetUncaughtExceptionHandler");
		if (get_handler && set_handler) {
			previous_uncaught_exception = get_handler();
			set_handler(native_uncaught_exception);
		}
	}
	say("fb_nativeui: %s: native pixel modes enabled, density %.9f, artwork family 3\n", getprogname(), native_density());
}
