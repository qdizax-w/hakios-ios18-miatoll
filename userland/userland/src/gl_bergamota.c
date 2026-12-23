/*
 * What board/gl.h asks, by the Mesa of the Adreno 618 (graphics/arcturus/tools/mesa: 25.0.7, freedreno over the
 * kernel's DarwinGPU, and OSMesa with the Bergamota project's entries for IOSurfaces). As gl_osmesa.c, but a
 * surface's memory becomes a texture through OSMesaBergamotaAttachDirect() instead of OES_EGL_image.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "board/gl.h"

/* GL/osmesa.h of that Mesa (its number for the OpenGL ES profile is not the one gl_osmesa.c has) */
#define OSMESA_RGBA                     0x1908
#define OSMESA_FORMAT                   0x22
#define OSMESA_DEPTH_BITS               0x30
#define OSMESA_STENCIL_BITS             0x31
#define OSMESA_PROFILE                  0x33
#define OSMESA_ES_PROFILE               0x36
#define OSMESA_CONTEXT_MAJOR_VERSION    0x36
#define OSMESA_CONTEXT_MINOR_VERSION    0x37
#define GL_UNSIGNED_BYTE                0x1401
#define GL_TEXTURE_BINDING_2D           0x8069

typedef struct osmesa_context *OSMesaContext;
extern OSMesaContext OSMesaCreateContextAttribs(const int *attributes, OSMesaContext share);
extern unsigned char OSMesaMakeCurrent(OSMesaContext context, void *buffer, unsigned type, int width, int height);
extern void OSMesaDestroyContext(OSMesaContext context);
extern int OSMesaBergamotaActive(void);
extern int OSMesaBergamotaAttachDirect(unsigned texture, uint32_t surface);
extern void OSMesaBergamotaForgetSurface(uint32_t surface);
extern void glGetIntegerv(unsigned name, int *value);
extern unsigned glGetError(void);

#define WINDOW  16                              /* (nothing is drawn into it: see gl_osmesa.c) */

struct darwin_gl {
	OSMesaContext context;
	unsigned char window[WINDOW * WINDOW * 4];
};

struct darwin_gl *
darwin_gl_create(int version)
{
	const int attributes[] = {
		OSMESA_FORMAT, OSMESA_RGBA, OSMESA_DEPTH_BITS, 0, OSMESA_STENCIL_BITS, 0,
		OSMESA_PROFILE, OSMESA_ES_PROFILE, OSMESA_CONTEXT_MAJOR_VERSION, version, OSMESA_CONTEXT_MINOR_VERSION, 0,
		0
	};
	struct darwin_gl *gl = calloc(1, sizeof(*gl));

	if (gl != NULL && (gl->context = OSMesaCreateContextAttribs(attributes, NULL)) == NULL) {
		free(gl);
		gl = NULL;
	}
	return gl;
}

int
darwin_gl_make_current(struct darwin_gl *gl)
{
	if (gl == NULL) {
		return OSMesaMakeCurrent(NULL, NULL, 0, 0, 0);
	}
	return OSMesaMakeCurrent(gl->context, gl->window, GL_UNSIGNED_BYTE, WINDOW, WINDOW);
}

void
darwin_gl_destroy(struct darwin_gl *gl)
{
	OSMesaDestroyContext(gl->context);
	free(gl);
}

const char *
darwin_gl_library(void)
{
	return "Mesa 25.0.7, off-screen, for the Adreno 618";
}

int
darwin_gl_surface_texture(struct darwin_gl *gl, uint32_t surface)
{
	int texture = 0, done;

	(void)gl;
	if (!OSMesaBergamotaActive()) {
		return 0;                       /* (its software driver) */
	}
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
	if (texture == 0) {
		return 0;
	}
	while (glGetError() != 0) {
	}
	done = OSMesaBergamotaAttachDirect((unsigned)texture, surface);
	/*
	 * The library keeps what it made of a surface, and that it refused one, by the surface's number, until told to
	 * forget: a number is soon another surface's. The texture holds the memory by itself.
	 */
	OSMesaBergamotaForgetSurface(surface);
	return done && glGetError() == 0;
}
