/*
 * First in libdarwin-gl.dylib: the shim's switches, which it reads from the environment, from the kernel's boot-args
 * (launchd passes backboardd none of ours). libdarwin.dylib opens this library in backboardd when the kernel keeps a GPU
 * on (userland/userland/src/inject.c, opengl_es(); gl=0: not).
 *   gldebug=1       what the shim, Mesa and the kernel connection say, to the console and so to the log of the run
 *   glenv=N=V       N=V into the environment (as many as wanted): BGL_NODIRECT=1, FD_MESA_DEBUG=sysmem ...
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

void darwin_gl_setup(void);

__attribute__((constructor(101))) void
darwin_gl_setup(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	int out;

	setenv("BGL_CA_HOOK", "1", 0);
	/* (compiled shaders, kept for as long as the phone runs: a window server started again has them at once) */
	(void)mkdir("/private/var/tmp/darwin-gl-cache", 0700);
	setenv("MESA_SHADER_CACHE_DIR", "/private/var/tmp/darwin-gl-cache", 0);
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	if (strstr(arguments, "gldebug=1") != NULL) {
		setenv("EAGL_SHIM_DEBUG", "1", 0);
		setenv("BERGAMOTA_GPU_DEBUG", "1", 0);
	}
	/* (always: a refusal of the hook or of the GPU is a line or two) */
	if ((out = open("/dev/console", O_WRONLY | O_NOCTTY)) >= 0) {
		dup2(out, STDERR_FILENO);
		close(out);
		setvbuf(stderr, NULL, _IOLBF, 1024);
	}
	for (const char *a = arguments; (a = strstr(a, "glenv=")) != NULL; a += 6) {
		char setting[128];
		size_t length = strcspn(a + 6, " ");
		char *equals;

		if ((a != arguments && a[-1] != ' ') || length == 0 || length >= sizeof(setting)) {
			continue;
		}
		memcpy(setting, a + 6, length);
		setting[length] = 0;
		if ((equals = strchr(setting, '=')) != NULL) {
			*equals = 0;
			setenv(setting, equals + 1, 1);
		}
	}
	fprintf(stderr, "darwin-gl: loaded\n");
}
