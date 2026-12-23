/*
 * What src/eagl.c asks of the OpenGL ES library behind it besides the gl* functions: see
 * src/gl_osmesa.c, the one implementation there is.
 */
#ifndef DARWIN_GL_H
#define DARWIN_GL_H

struct darwin_gl;

struct darwin_gl *darwin_gl_create(int version);              /* a context of OpenGL ES 2 or 3; NULL: none to be had */
int darwin_gl_make_current(struct darwin_gl *gl);             /* ... the calling thread's (NULL: none); 0 on failure */
void darwin_gl_destroy(struct darwin_gl *gl);
const char *darwin_gl_library(void);                           /* for the log */

/*
 * The texture bound to GL_TEXTURE_2D made of an IOSurface's own memory: what is drawn into the
 * texture is in the surface, what is in the surface is what the texture shows, and nobody copies.
 * For a library whose driver can do that (a GPU's) and a surface it can do it with. 0: not
 * done; the texture is to be filled and read back with OpenGL ES calls.
 */
int darwin_gl_surface_texture(struct darwin_gl *gl, uint32_t surface);

/*
 * CoreAnimation draws a layer's pixels with one of ninety "functions" (a fragment shader each); these
 * are the names its Metal renderer has for them, four characters a function, in their order.
 */
#define DARWIN_CA_FUNCTIONS \
	"clr img ida cim cid mua m1a lrp lrc lra add spl s1a cma bds bco bim c33 c3b c4b c4p c3a c3x c4x bia grl ds4 ds6 " \
	"ds8 ups db2 db4 nb7 n11 n15 n19 n23 n27 vrd vrb sb3 axl rad rac con vcm vdk vlt map mpc crv hue clm hom opa met " \
	"srl ega sdr alt p3c edr hrm lut ovr ovl lub aup alm stl pc0 pc1 prc psl ps0 ps1 psm psr pcr pbl peo bib asg a75 " \
	"a50 atc ipc apl 3dl cst "

/*
 * Those are 16.5's, and their numbers are 16.5's. 18.7.8 has 106 functions, with new ones among the old, so
 * that nearly every number is another (its table of names: 0x1e7311c58, unslid; src/ca18_hook.c). Here a function
 * is called by its 16.5 number on every version; the ones that are 18.7.8's own come after those.
 */
#define DARWIN_CA_FUNCTIONS_18 \
	"pnc c3s cab rbw rim srm bri brj bro rio egm ast edc ced s2l l2s sta irb "
#define DARWIN_CA_COUNT (90 + 18)

/* The number here of each function of the running CoreAnimation by its own number (DARWIN_CA_COUNT: not known); 16.5's without this. */
void darwin_gl_function_numbers(const uint8_t numbers[256]);

#endif
