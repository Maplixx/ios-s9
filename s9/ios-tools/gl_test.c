/*
 * gl_test: standalone OpenGL ES 2/3 test against libOSMesa.8.dylib + Freedreno (SweetGPU) on S9.
 *
 * Tests:
 *   1. OSMesa ES 3.0 context creation -> print GL_VENDOR, GL_RENDERER, GL_VERSION.
 *   2. Shader compile/link + offscreen FBO triangle draw + glFinish + glReadPixels verification.
 *   3. Zero-copy IOSurface ('BGRA', 64x64) import via glEGLImageTargetTexture2DOES -> FBO clear+draw
 *      -> glFinish -> IOSurfaceLock pixel check.
 *   4. kern.sweet_gpu_submits / kern.sweet_gpu_status sysctl checks.
 *   Optional: "gl_test fill [WIDTH HEIGHT]" runs fillrate benchmark.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* GL/osmesa.h and GLES2/gl2.h of Mesa */
typedef struct osmesa_context *OSMesaContext;
extern OSMesaContext OSMesaCreateContextAttribs(const int *attributes, OSMesaContext share);
extern unsigned char OSMesaMakeCurrent(OSMesaContext context, void *buffer, unsigned type, int width, int height);
extern void OSMesaDestroyContext(OSMesaContext context);
extern void (*OSMesaGetProcAddress(const char *name))(void);

extern const unsigned char *glGetString(unsigned name);
extern unsigned glGetError(void);
extern void glGenTextures(int n, unsigned *names);
extern void glDeleteTextures(int n, const unsigned *names);
extern void glBindTexture(unsigned target, unsigned texture);
extern void glTexImage2D(unsigned target, int level, int internal, int width, int height, int border, unsigned format,
    unsigned type, const void *pixels);
extern void glTexParameteri(unsigned target, unsigned name, int value);
extern void glGenFramebuffers(int n, unsigned *names);
extern void glDeleteFramebuffers(int n, const unsigned *names);
extern void glBindFramebuffer(unsigned target, unsigned framebuffer);
extern void glFramebufferTexture2D(unsigned target, unsigned attachment, unsigned textarget, unsigned texture, int level);
extern unsigned glCheckFramebufferStatus(unsigned target);
extern void glViewport(int x, int y, int width, int height);
extern void glClearColor(float red, float green, float blue, float alpha);
extern void glClear(unsigned mask);
extern unsigned glCreateShader(unsigned type);
extern void glShaderSource(unsigned shader, int count, const char *const *strings, const int *lengths);
extern void glCompileShader(unsigned shader);
extern void glGetShaderiv(unsigned shader, unsigned name, int *value);
extern unsigned glCreateProgram(void);
extern void glAttachShader(unsigned program, unsigned shader);
extern void glBindAttribLocation(unsigned program, unsigned index, const char *name);
extern void glLinkProgram(unsigned program);
extern void glGetProgramiv(unsigned program, unsigned name, int *value);
extern void glUseProgram(unsigned program);
extern void glVertexAttribPointer(unsigned index, int size, unsigned type, unsigned char normalized, int stride,
    const void *pointer);
extern void glEnableVertexAttribArray(unsigned index);
extern void glDrawArrays(unsigned mode, int first, int count);
extern void glFinish(void);
extern void glEnable(unsigned what);
extern void glDisable(unsigned what);
extern void glBlendFunc(unsigned source, unsigned destination);
extern int glGetUniformLocation(unsigned program, const char *name);
extern void glUniform1i(int location, int value);
extern void glUniform4f(int location, float x, float y, float z, float w);
extern void glReadPixels(int x, int y, int width, int height, unsigned format, unsigned type, void *pixels);

#define OSMESA_RGBA                     0x1908
#define OSMESA_FORMAT                   0x22
#define OSMESA_DEPTH_BITS               0x30
#define OSMESA_STENCIL_BITS             0x31
#define OSMESA_PROFILE                  0x33
#define OSMESA_CONTEXT_MAJOR_VERSION    0x36
#define OSMESA_CONTEXT_MINOR_VERSION    0x37
#define OSMESA_ES_PROFILE               0x38

#define GL_TRIANGLES                    0x0004
#define GL_TRIANGLE_STRIP               0x0005
#define GL_ONE                          1
#define GL_ONE_MINUS_SRC_ALPHA          0x0303
#define GL_BLEND                        0x0be2
#define GL_LINEAR                       0x2601
#define GL_TEXTURE_2D                   0x0de1
#define GL_UNSIGNED_BYTE                0x1401
#define GL_FLOAT                        0x1406
#define GL_RGBA                         0x1908
#define GL_VENDOR                       0x1f00
#define GL_RENDERER                     0x1f01
#define GL_VERSION                      0x1f02
#define GL_NEAREST                      0x2600
#define GL_TEXTURE_MAG_FILTER           0x2800
#define GL_TEXTURE_MIN_FILTER           0x2801
#define GL_COLOR_BUFFER_BIT             0x4000
#define GL_FRAGMENT_SHADER              0x8b30
#define GL_VERTEX_SHADER                0x8b31
#define GL_COMPILE_STATUS               0x8b81
#define GL_LINK_STATUS                  0x8b82
#define GL_FRAMEBUFFER_COMPLETE         0x8cd5
#define GL_COLOR_ATTACHMENT0            0x8ce0
#define GL_FRAMEBUFFER                  0x8d40

static uint64_t
now_ms(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return mach_absolute_time() * base.numer / base.denom / 1000000;
}

static uint64_t
now_us(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return mach_absolute_time() * base.numer / base.denom / 1000;
}

static uint32_t
read_submits(void)
{
	uint32_t v = 0;
	size_t sz = sizeof(v);
	sysctlbyname("kern.sweet_gpu_submits", &v, &sz, NULL, 0);
	return v;
}

static void
print_gpu_status(const char *tag)
{
	char buf[512] = "";
	size_t sz = sizeof(buf) - 1;
	if (sysctlbyname("kern.sweet_gpu_status", buf, &sz, NULL, 0) == 0) {
		buf[sz] = '\0';
		printf("gl_test: %s status: %s\n", tag, buf);
	}
}

static unsigned
shader(unsigned type, const char *text)
{
	unsigned name = glCreateShader(type);
	int good = 0;

	glShaderSource(name, 1, &text, NULL);
	glCompileShader(name);
	glGetShaderiv(name, GL_COMPILE_STATUS, &good);
	if (!good) {
		printf("gl_test: shader compile failed\n");
	}
	return name;
}

static void
fill(int width, int height)
{
	static const float all[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	static const float some[] = { -0.1f, -0.1f, 0.1f, -0.1f, -0.1f, 0.1f, 0.1f, 0.1f };
	static const struct {
		const char *what;
		int clear, layers, textured, small;
	} kinds[] = {
		{ "a clear and nothing else", 1, 0, 0, 0 },
		{ "no clear, one small rectangle", 0, 1, 0, 1 },
		{ "a clear, 1 rectangle over all of it", 1, 1, 0, 0 },
		{ "a clear, 2 rectangles", 1, 2, 0, 0 },
		{ "a clear, 4 rectangles", 1, 4, 0, 0 },
		{ "a clear, 8 rectangles", 1, 8, 0, 0 },
		{ "a clear, 1 rectangle with a texture, blended", 1, 1, 1, 0 },
		{ "a clear, 2 such", 1, 2, 1, 0 },
		{ "a clear, 4 such", 1, 4, 1, 0 },
		{ "a clear, 8 such", 1, 8, 1, 0 },
	};
	unsigned target = 0, source = 0, framebuffer = 0, program;
	uint32_t *pixels = malloc((size_t)width * (size_t)height * 4);
	int textured, colour, good = 0;

	if (pixels == NULL) {
		return;
	}
	for (size_t i = 0; i < (size_t)width * (size_t)height; i++) {
		pixels[i] = 0x80404040u + ((uint32_t)i * 2654435761u >> 28);
	}
	glGenTextures(1, &source);
	glBindTexture(GL_TEXTURE_2D, source);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	free(pixels);
	glGenTextures(1, &target);
	glBindTexture(GL_TEXTURE_2D, target);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
	program = glCreateProgram();
	glAttachShader(program, shader(GL_VERTEX_SHADER,
	    "attribute vec2 where; varying vec2 at;\n"
	    "void main() { gl_Position = vec4(where, 0.0, 1.0); at = where * 0.5 + 0.5; }\n"));
	glAttachShader(program, shader(GL_FRAGMENT_SHADER,
	    "precision mediump float; varying vec2 at; uniform sampler2D picture; uniform int textured; uniform vec4 colour;\n"
	    "void main() { gl_FragColor = textured != 0 ? texture2D(picture, at) * colour : colour; }\n"));
	glBindAttribLocation(program, 0, "where");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &good);
	if (!good || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		printf("gl_test: fill: no program or no framebuffer\n");
		return;
	}
	glUseProgram(program);
	textured = glGetUniformLocation(program, "textured");
	colour = glGetUniformLocation(program, "colour");
	glUniform1i(glGetUniformLocation(program, "picture"), 0);
	glBindTexture(GL_TEXTURE_2D, source);
	glViewport(0, 0, width, height);
	glEnableVertexAttribArray(0);
	glClearColor(0.1f, 0.1f, 0.2f, 1.0f);
	printf("gl_test: fill: frames of %d x %d (%d KB), the shortest of 16 each:\n", width, height, width * height / 256);
	for (unsigned k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
		uint64_t least = ~0ull, most = 0;

		glUniform1i(textured, kinds[k].textured);
		if (kinds[k].textured) {
			glEnable(GL_BLEND);
			glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		} else {
			glDisable(GL_BLEND);
		}
		glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, kinds[k].small ? some : all);
		for (int frame = 0; frame < 16; frame++) {
			uint64_t began = now_us(), took;

			if (kinds[k].clear) {
				glClear(GL_COLOR_BUFFER_BIT);
			}
			for (int layer = 0; layer < kinds[k].layers; layer++) {
				glUniform4f(colour, 0.2f + 0.1f * (float)layer, 0.5f, 0.3f, 0.5f);
				glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			}
			glFinish();
			took = now_us() - began;
			least = took < least ? took : least;
			most = took > most ? took : most;
		}
		printf("gl_test: fill: %-46s %5llu us (the longest %llu)\n", kinds[k].what,
		    (unsigned long long)least, (unsigned long long)most);
	}
	printf("gl_test: fill: error %#x\n", glGetError());
}

static IOSurfaceRef
make_bgra_surface(int width, int height)
{
	int bpr = ((width * 4) + 63) & ~63;
	int size = bpr * height;
	int bpe = 4;
	uint32_t fmt = 'BGRA';
	CFMutableDictionaryRef dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 6,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (!dict) {
		return NULL;
	}
	CFNumberRef n_w = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &width);
	CFNumberRef n_h = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height);
	CFNumberRef n_bpe = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bpe);
	CFNumberRef n_bpr = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bpr);
	CFNumberRef n_sz = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &size);
	CFNumberRef n_fmt = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmt);
	CFDictionarySetValue(dict, kIOSurfaceWidth, n_w);
	CFDictionarySetValue(dict, kIOSurfaceHeight, n_h);
	CFDictionarySetValue(dict, kIOSurfaceBytesPerElement, n_bpe);
	CFDictionarySetValue(dict, kIOSurfaceBytesPerRow, n_bpr);
	CFDictionarySetValue(dict, kIOSurfaceAllocSize, n_sz);
	CFDictionarySetValue(dict, kIOSurfacePixelFormat, n_fmt);
	IOSurfaceRef surf = IOSurfaceCreate(dict);
	CFRelease(n_w);
	CFRelease(n_h);
	CFRelease(n_bpe);
	CFRelease(n_bpr);
	CFRelease(n_sz);
	CFRelease(n_fmt);
	CFRelease(dict);
	return surf;
}

static int
test_iosurface_egl_image(unsigned program)
{
	void (*image_target)(unsigned target, void *image) =
	    (void (*)(unsigned, void *))OSMesaGetProcAddress("glEGLImageTargetTexture2DOES");
	if (image_target == NULL) {
		printf("gl_test: iosurface: glEGLImageTargetTexture2DOES not exported\n");
		return 1;
	}
	const int w = 64, h = 64;
	IOSurfaceRef surf = make_bgra_surface(w, h);
	if (!surf) {
		printf("gl_test: iosurface: IOSurfaceCreate failed\n");
		return 1;
	}
	uint32_t sid = IOSurfaceGetID(surf);
	size_t bpr = IOSurfaceGetBytesPerRow(surf);

	/* Seed IOSurface with sentinel pattern first */
	if (IOSurfaceLock(surf, 0, NULL) == 0) {
		memset(IOSurfaceGetBaseAddress(surf), 0x33, bpr * h);
		IOSurfaceUnlock(surf, 0, NULL);
	}

	while (glGetError() != 0) {}

	unsigned tex = 0, fbo = 0;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	image_target(GL_TEXTURE_2D, (void *)(uintptr_t)sid);
	unsigned e1 = glGetError();
	if (e1 != 0) {
		printf("gl_test: iosurface: glEGLImageTargetTexture2DOES(id=%u) err=%#x\n", sid, e1);
		CFRelease(surf);
		return 1;
	}

	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	unsigned st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (st != GL_FRAMEBUFFER_COMPLETE) {
		printf("gl_test: iosurface: FBO incomplete (%#x)\n", st);
		glDeleteFramebuffers(1, &fbo);
		glDeleteTextures(1, &tex);
		CFRelease(surf);
		return 1;
	}

	static const float tri[] = {
		-0.75f, -0.75f, 1.0f, 0.0f, 0.0f,
		 0.75f, -0.75f, 0.0f, 1.0f, 0.0f,
		 0.00f,  0.75f, 0.0f, 0.0f, 1.0f,
	};
	glUseProgram(program);
	glViewport(0, 0, w, h);
	glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glVertexAttribPointer(0, 2, GL_FLOAT, 0, 5 * sizeof(float), tri);
	glVertexAttribPointer(1, 3, GL_FLOAT, 0, 5 * sizeof(float), tri + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glFinish();

	int ok = 0;
	if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) == 0) {
		const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
		const uint8_t *corner = base + 1 * bpr + 1 * 4;
		const uint8_t *mid = base + (h / 2) * bpr + (w / 2) * 4;
		uint32_t bgra_corner = *(const uint32_t *)corner;
		uint32_t bgra_mid = *(const uint32_t *)mid;
		/* BGRA8888 clear=(0.1,0.2,0.3,1.0) -> B~76 G~51 R~25 A=255; triangle center should have RGB>60 */
		printf("gl_test: iosurface id=%u bpr=%zu corner(BGRA)=%02x,%02x,%02x,%02x (%#x) mid(BGRA)=%02x,%02x,%02x,%02x (%#x)\n",
		    sid, bpr, corner[0], corner[1], corner[2], corner[3], bgra_corner,
		    mid[0], mid[1], mid[2], mid[3], bgra_mid);
		ok = (corner[3] == 255 && bgra_corner != 0x33333333u && bgra_mid != bgra_corner && mid[3] == 255);
		IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
	}

	glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &tex);
	CFRelease(surf);
	return ok ? 0 : 1;
}

int
main(int argc, char **argv)
{
	static const int attributes[] = {
		OSMESA_FORMAT, OSMESA_RGBA, OSMESA_DEPTH_BITS, 24, OSMESA_STENCIL_BITS, 8,
		OSMESA_PROFILE, OSMESA_ES_PROFILE, OSMESA_CONTEXT_MAJOR_VERSION, 3, OSMESA_CONTEXT_MINOR_VERSION, 0, 0
	};
	static const float corners[] = {
		-0.75f, -0.75f, 1, 0, 0,
		 0.75f, -0.75f, 0, 1, 0,
		 0.00f,  0.75f, 0, 0, 1,
	};
	static unsigned char window[16 * 16 * 4];
	int width = argc > 2 ? atoi(argv[1]) : 512;
	int height = argc > 2 ? atoi(argv[2]) : 512;
	unsigned texture = 0, framebuffer = 0, program, coloured = 0;
	uint8_t *drawn;
	uint64_t began, drew, read;
	OSMesaContext context;
	int good = 0;
	uint32_t sub_before, sub_after;

	sub_before = read_submits();
	context = OSMesaCreateContextAttribs(attributes, NULL);
	if (context == NULL || !OSMesaMakeCurrent(context, window, GL_UNSIGNED_BYTE, 16, 16)) {
		printf("gl_test: no OpenGL ES context\n");
		return 1;
	}
	const char *vendor = (const char *)glGetString(GL_VENDOR);
	const char *renderer = (const char *)glGetString(GL_RENDERER);
	const char *version = (const char *)glGetString(GL_VERSION);
	printf("gl_test: %s; %s; %s\n", vendor ? vendor : "?", renderer ? renderer : "?", version ? version : "?");

	if (argc > 1 && strcmp(argv[1], "fill") == 0) {
		fill(argc > 3 ? atoi(argv[2]) : 1440, argc > 3 ? atoi(argv[3]) : 2960);
		OSMesaDestroyContext(context);
		return 0;
	}

	began = now_ms();
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		printf("gl_test: framebuffer incomplete\n");
		OSMesaDestroyContext(context);
		return 1;
	}
	program = glCreateProgram();
	glAttachShader(program, shader(GL_VERTEX_SHADER,
	    "attribute vec2 where; attribute vec3 colour; varying vec3 c;\n"
	    "void main() { gl_Position = vec4(where, 0.0, 1.0); c = colour; }\n"));
	glAttachShader(program, shader(GL_FRAGMENT_SHADER,
	    "precision mediump float; varying vec3 c;\n"
	    "void main() { gl_FragColor = vec4(c, 1.0); }\n"));
	glBindAttribLocation(program, 0, "where");
	glBindAttribLocation(program, 1, "colour");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &good);
	if (!good) {
		printf("gl_test: program link failed\n");
		OSMesaDestroyContext(context);
		return 1;
	}
	glUseProgram(program);
	glViewport(0, 0, width, height);
	glClearColor(0.1f, 0.1f, 0.2f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glVertexAttribPointer(0, 2, GL_FLOAT, 0, 5 * sizeof(float), corners);
	glVertexAttribPointer(1, 3, GL_FLOAT, 0, 5 * sizeof(float), corners + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glFinish();
	drew = now_ms();

	drawn = malloc((size_t)width * (size_t)height * 4);
	if (drawn == NULL) {
		OSMesaDestroyContext(context);
		return 1;
	}
	memset(drawn, 0x55, (size_t)width * (size_t)height * 4);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, drawn);
	read = now_ms();

	for (size_t i = 0; i < (size_t)width * (size_t)height; i++) {
		const uint8_t *p = drawn + i * 4;
		coloured += (p[0] > 60 || p[1] > 60 || p[2] > 60);
	}
#define PIXEL(x, y) drawn[((size_t)(y) * (size_t)width + (size_t)(x)) * 4], drawn[((size_t)(y) * (size_t)width + (size_t)(x)) * 4 + 1], \
	    drawn[((size_t)(y) * (size_t)width + (size_t)(x)) * 4 + 2], drawn[((size_t)(y) * (size_t)width + (size_t)(x)) * 4 + 3]
	printf("gl_test: %d x %d drawn in %llu ms, read back in %llu ms; err %#x; corner %u,%u,%u,%u mid %u,%u,%u,%u red %u,%u,%u,%u green %u,%u,%u,%u blue %u,%u,%u,%u; lit %u/%u (%u%%)\n",
	    width, height, (unsigned long long)(drew - began), (unsigned long long)(read - drew), glGetError(),
	    PIXEL(2, 2), PIXEL(width / 2, height / 2), PIXEL(width * 15 / 100, height * 22 / 100),
	    PIXEL(width * 85 / 100, height * 22 / 100), PIXEL(width / 2, height * 80 / 100),
	    coloured, (unsigned)(width * height), (unsigned)((uint64_t)coloured * 100 / (uint64_t)(width * height)));
	free(drawn);

	int surf_rc = test_iosurface_egl_image(program);
	sub_after = read_submits();
	printf("gl_test: submits %u -> %u (delta +%u); iosurface=%s\n",
	    sub_before, sub_after, sub_after - sub_before, surf_rc == 0 ? "PASS" : "FAIL");
	print_gpu_status("after");

	int pass = (renderer != NULL && strstr(renderer, "FD630") != NULL && coloured > 0 && surf_rc == 0 && sub_after > sub_before);
	printf("gl_test: %s\n", pass ? "PASS" : "FAIL");
	OSMesaDestroyContext(context);
	return pass ? 0 : 1;
}

