/*
 * libhakios.ci.dylib: force CoreImage CIContext to use Apple's native CPU software
 * renderer in user apps where libhakios.gl.dylib is not loaded.
 *
 * Without this, apps rendering CIImage (such as WhatsApp's Companion QR code via
 * CIQRCodeGenerator -> UIKitCore -> +[CIContext contextWithOptions:]) fall back to
 * EAGLContext with no OpenGL ES driver and SIGSEGV at glDisable(GL_DEPTH_TEST).
 */
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static id (*orig_initWithOptions)(id, SEL, NSDictionary *);

static void say(const char *msg)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, msg, strlen(msg));
		close(fd);
	}
}

static NSDictionary *with_software_renderer(NSDictionary *options)
{
	NSMutableDictionary *opts = options ? [options mutableCopy] : [NSMutableDictionary dictionary];
	opts[kCIContextUseSoftwareRenderer] = @YES;
	return opts;
}

static id hooked_initWithOptions(id self, SEL _cmd, NSDictionary *options)
{
	return orig_initWithOptions(self, _cmd, with_software_renderer(options));
}

static id hooked_init(id self, SEL _cmd)
{
	(void)_cmd;
	return [(CIContext *)self initWithOptions:with_software_renderer(nil)];
}

static id hooked_contextWithEAGLContext(id self, SEL _cmd, id eaglContext)
{
	(void)_cmd;
	(void)eaglContext;
	return [(Class)self contextWithOptions:with_software_renderer(nil)];
}

static id hooked_contextWithEAGLContextOptions(id self, SEL _cmd, id eaglContext, NSDictionary *options)
{
	(void)_cmd;
	(void)eaglContext;
	return [(Class)self contextWithOptions:with_software_renderer(options)];
}

__attribute__((constructor))
static void hakios_ci_init(void)
{
	@autoreleasepool {
		Class cls = [CIContext class];
		if (cls == Nil) return;

		Method mInitOpts = class_getInstanceMethod(cls, @selector(initWithOptions:));
		if (mInitOpts != NULL) {
			orig_initWithOptions = (id (*)(id, SEL, NSDictionary *))method_getImplementation(mInitOpts);
			method_setImplementation(mInitOpts, (IMP)hooked_initWithOptions);
		}

		Method mInit = class_getInstanceMethod(cls, @selector(init));
		if (mInit != NULL) {
			method_setImplementation(mInit, (IMP)hooked_init);
		}

		Method mEagl = class_getClassMethod(cls, NSSelectorFromString(@"contextWithEAGLContext:"));
		if (mEagl != NULL) {
			method_setImplementation(mEagl, (IMP)hooked_contextWithEAGLContext);
		}

		Method mEaglOpts = class_getClassMethod(cls, NSSelectorFromString(@"contextWithEAGLContext:options:"));
		if (mEaglOpts != NULL) {
			method_setImplementation(mEaglOpts, (IMP)hooked_contextWithEAGLContextOptions);
		}

		say("hakios: ci_swrender: hooked CIContext -> software renderer\n");
	}
}
