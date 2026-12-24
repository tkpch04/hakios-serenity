/*
 * libhakios.ci.dylib: runtime shims for WhatsApp (and CoreImage-using apps) on HakiOS:
 *
 * 1. Load OpenGLES.framework + /redwood/lib/libhakios.gl.dylib so CoreImage's
 *    CI::GLContext (CIQRCodeGenerator -> UIKitCore) gets a real EAGLContext with
 *    a populated GLIFunctionDispatch table instead of SIGSEGVing at glDisable().
 *
 * 2. Suppress CallKit's handleConnectionInterruptionForProvider: loop. Without
 *    callservicesd running, CXXPCProvider immediately disconnects and fires
 *    providerDidReset: ~250 times/sec on main-thread, causing WhatsApp to recreate
 *    CXProvider in an infinite busy-loop that freezes UI scrolling and touch input.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void say(const char *msg)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, msg, strlen(msg));
		close(fd);
	}
}

static void noop_interruption(id self, SEL _cmd, id arg)
{
	(void)self;
	(void)_cmd;
	(void)arg;
}

static void hook_callkit_no_reset_loop(void)
{
	if (dlopen("/System/Library/Frameworks/CallKit.framework/CallKit", RTLD_LAZY | RTLD_GLOBAL) == NULL) {
		return;
	}
	const char *classes[] = { "CXAbstractProvider", "CXProvider", "CXXPCProvider" };
	SEL sels[] = {
		sel_registerName("handleConnectionInterruptionForProvider:"),
		sel_registerName("providerSourceInvalidated:"),
	};
	int hooked = 0;
	for (size_t c = 0; c < sizeof(classes) / sizeof(classes[0]); c++) {
		Class cls = objc_getClass(classes[c]);
		if (cls == Nil) continue;
		for (size_t s = 0; s < sizeof(sels) / sizeof(sels[0]); s++) {
			Method m = class_getInstanceMethod(cls, sels[s]);
			if (m != NULL) {
				method_setImplementation(m, (IMP)noop_interruption);
				hooked++;
			}
		}
	}
	if (hooked > 0) {
		say("hakios: ci: suppressed CallKit connection-interruption reset loop\n");
	}
}

__attribute__((constructor))
static void hakios_ci_init(void)
{
	void *gles = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_NOW | RTLD_GLOBAL);
	if (gles == NULL) {
		say("hakios: ci: failed to dlopen OpenGLES\n");
	} else {
		void *gl = dlopen("/redwood/lib/libhakios.gl.dylib", RTLD_NOW | RTLD_GLOBAL);
		if (gl == NULL) {
			char buf[256];
			snprintf(buf, sizeof(buf), "hakios: ci: failed to dlopen libhakios.gl.dylib: %s\n", dlerror() ?: "?");
			say(buf);
		} else {
			say("hakios: ci: loaded OpenGLES + libhakios.gl.dylib for CoreImage\n");
		}
	}
	hook_callkit_no_reset_loop();
}
