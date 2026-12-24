/*
 * libhakios.ci.dylib: bring up OpenGL ES (libhakios.gl.dylib) inside user apps such as
 * WhatsApp so CoreImage's CI::GLContext (used by CIQRCodeGenerator -> UIKitCore) gets a
 * real EAGLContext with a populated GLIFunctionDispatch table instead of SIGSEGVing at
 * glDisable(GL_DEPTH_TEST) with a NULL dispatch pointer.
 *
 * OpenGLES.framework is dlopen'd first so EAGLContext is registered before eagl.c's
 * constructor runs and swizzles its methods.
 */
#include <dlfcn.h>
#include <fcntl.h>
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

__attribute__((constructor))
static void hakios_ci_init(void)
{
	void *gles = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_NOW | RTLD_GLOBAL);
	if (gles == NULL) {
		say("hakios: ci: failed to dlopen OpenGLES\n");
		return;
	}
	void *gl = dlopen("/redwood/lib/libhakios.gl.dylib", RTLD_NOW | RTLD_GLOBAL);
	if (gl == NULL) {
		char buf[256];
		snprintf(buf, sizeof(buf), "hakios: ci: failed to dlopen libhakios.gl.dylib: %s\n", dlerror() ?: "?");
		say(buf);
		return;
	}
	say("hakios: ci: loaded OpenGLES + libhakios.gl.dylib for CoreImage\n");
}
