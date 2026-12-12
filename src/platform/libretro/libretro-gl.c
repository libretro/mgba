/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifdef BUILD_LIBRETRO_GL

#include "libretro-gl.h"

#include <mgba/internal/gba/renderers/gl.h>

#define LIBRETRO_GL_MAX_SCALE 16

struct LibretroGLFunctions libretroGL;

static struct retro_hw_render_callback hw;
static struct mCore* gbaCore;
static retro_log_printf_t logMessage;
static unsigned scale;
static GLuint outputTexture;
static GLuint outputFramebuffer;
static bool contextPending;
static bool isEs;

void LibretroGLClearDepth(double depth) {
#ifndef __ANDROID__
	if (!isEs) {
		libretroGL.clearDepth(depth);
		return;
	}
#endif
	libretroGL.clearDepthf(depth);
}

static void _releaseRenderer(bool contextValid) {
	if (outputTexture) {
		if (!contextValid) {
			GBACoreGLContextLost(gbaCore);
		}
		gbaCore->setVideoGLTex(gbaCore, (unsigned) -1);
		mCoreConfigSetIntValue(&gbaCore->config, "hwaccelVideo", 0);
		gbaCore->reloadConfigOption(gbaCore, "hwaccelVideo", NULL);
		if (contextValid) {
			glDeleteTextures(1, &outputTexture);
		}
		outputTexture = 0;
		outputFramebuffer = 0;
	}
}

static void RETRO_CALLCONV _contextReset(void) {
	/* A reset can arrive without a destroy callback. The old GL names have
	 * no meaning in the new context. Keep the emulated video state. */
	_releaseRenderer(false);
	contextPending = true;
}

static void RETRO_CALLCONV _contextDestroy(void) {
	_releaseRenderer(true);
	contextPending = false;
}

static bool _requestContext(retro_environment_t environment, enum retro_hw_context_type type) {
	hw = (struct retro_hw_render_callback) {
		.context_type = type,
		.context_reset = _contextReset,
		.context_destroy = _contextDestroy,
		.version_major = 3,
		.version_minor = type == RETRO_HW_CONTEXT_OPENGL_CORE ? 3 : 0,
	};
	return environment(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw);
}

void LibretroGLLoad(struct mCore* core, retro_environment_t environment, retro_log_printf_t logger) {
	if (core->platform(core) != mPLATFORM_GBA) {
		return;
	}

	struct retro_variable variable = { .key = "mgba_gba_resolution" };
	if (!environment(RETRO_ENVIRONMENT_GET_VARIABLE, &variable) || !variable.value) {
		return;
	}
	char* end;
	long requested = strtol(variable.value, &end, 10);
	if (end == variable.value || *end || requested < 2 || requested > LIBRETRO_GL_MAX_SCALE) {
		return;
	}

	enum retro_hw_context_type preferred = RETRO_HW_CONTEXT_NONE;
	bool canSwitch = environment(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
	bool accepted = false;
#ifdef __ANDROID__
	if (canSwitch || preferred == RETRO_HW_CONTEXT_NONE || preferred == RETRO_HW_CONTEXT_OPENGL_CORE ||
	    preferred == RETRO_HW_CONTEXT_OPENGL || preferred == RETRO_HW_CONTEXT_OPENGLES2 ||
	    preferred == RETRO_HW_CONTEXT_OPENGLES3 || preferred == RETRO_HW_CONTEXT_OPENGLES_VERSION) {
		accepted = _requestContext(environment, RETRO_HW_CONTEXT_OPENGLES3);
	}
#else
	if (preferred == RETRO_HW_CONTEXT_OPENGLES3 || preferred == RETRO_HW_CONTEXT_OPENGLES_VERSION ||
	    preferred == RETRO_HW_CONTEXT_OPENGLES2) {
		accepted = _requestContext(environment, RETRO_HW_CONTEXT_OPENGLES3);
	}
	if (!accepted && (canSwitch || preferred == RETRO_HW_CONTEXT_NONE ||
	                  preferred == RETRO_HW_CONTEXT_OPENGL_CORE || preferred == RETRO_HW_CONTEXT_OPENGL)) {
		accepted = _requestContext(environment, RETRO_HW_CONTEXT_OPENGL_CORE);
		if (!accepted && preferred == RETRO_HW_CONTEXT_OPENGL) {
			accepted = _requestContext(environment, RETRO_HW_CONTEXT_OPENGL);
		}
	}
#endif
	if (!accepted) {
		if (logger) {
			logger(RETRO_LOG_WARN, "GBA upscaling requires OpenGL 3.3 or OpenGL ES 3.0. Using software rendering.\n");
		}
		contextPending = false;
		return;
	}

	gbaCore = core;
	logMessage = logger;
	scale = requested;
}

void LibretroGLUnload(void) {
	_contextDestroy();
	scale = 0;
	gbaCore = NULL;
	logMessage = NULL;
}

unsigned LibretroGLMaxScale(void) {
	return scale ? scale : 1;
}

static bool _loadFunctions(void) {
	if (!hw.get_proc_address || !hw.get_current_framebuffer) {
		return false;
	}
#define LIBRETRO_GL_LOAD(type, name) \
	libretroGL.name ## _ptr = (type) hw.get_proc_address(#name); \
	if (!libretroGL.name ## _ptr) { \
		return false; \
	}
	LIBRETRO_GL_FUNCTIONS(LIBRETRO_GL_LOAD)
#undef LIBRETRO_GL_LOAD

	const char* version = (const char*) glGetString(GL_VERSION);
	if (!version) {
		return false;
	}
	isEs = strncmp(version, "OpenGL ES ", strlen("OpenGL ES ")) == 0;
	GLint major = 0;
	GLint minor = 0;
	glGetIntegerv(GL_MAJOR_VERSION, &major);
	glGetIntegerv(GL_MINOR_VERSION, &minor);
	if (major < 3 || (!isEs && major == 3 && minor < 3)) {
		return false;
	}
#ifndef __ANDROID__
	if (!isEs) {
		libretroGL.clearDepth = (PFNGLCLEARDEPTHPROC) hw.get_proc_address("glClearDepth");
		return libretroGL.clearDepth != NULL;
	}
#endif
	libretroGL.clearDepthf = (PFNGLCLEARDEPTHFPROC) hw.get_proc_address("glClearDepthf");
	return libretroGL.clearDepthf != NULL;
}

static void _prepareGLState(void) {
	/* The frontend or a previous frame may have left GL state bound. */
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_RASTERIZER_DISCARD);
#ifndef __ANDROID__
	if (!isEs) {
		glDisable(GL_FRAMEBUFFER_SRGB);
	}
#endif
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
	glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
	/* The final composition samples textures on units 0 through 8. */
	for (unsigned i = 0; i <= 8; ++i) {
		glBindSampler(i, 0);
	}
	glActiveTexture(GL_TEXTURE0);
}

static bool _createRenderer(void) {
	if (!_loadFunctions()) {
		return false;
	}
	GLint maxTexture = 0;
	GLint maxViewport[2] = { 0, 0 };
	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
	glGetIntegerv(GL_MAX_VIEWPORT_DIMS, maxViewport);
	int width = GBA_VIDEO_HORIZONTAL_PIXELS * scale;
	int height = GBA_VIDEO_VERTICAL_PIXELS * scale;
	if (maxTexture < width || maxTexture < height || maxViewport[0] < width || maxViewport[1] < height) {
		return false;
	}

	_prepareGLState();
	glGenTextures(1, &outputTexture);
	if (!outputTexture) {
		return false;
	}
	gbaCore->setVideoGLTex(gbaCore, outputTexture);
	mCoreConfigSetIntValue(&gbaCore->config, "videoScale", scale);
	mCoreConfigSetIntValue(&gbaCore->config, "hwaccelVideo", 1);
	gbaCore->reloadConfigOption(gbaCore, "hwaccelVideo", NULL);
	outputFramebuffer = GBACoreGLFramebuffer(gbaCore);
	if (!outputFramebuffer) {
		_releaseRenderer(true);
		return false;
	}
	return true;
}

bool LibretroGLPrepare(void) {
	if (contextPending && scale) {
		contextPending = false;
		if (!_createRenderer() && logMessage) {
			logMessage(RETRO_LOG_WARN, "Could not initialize the GBA OpenGL renderer. Using software rendering.\n");
		}
	} else if (outputFramebuffer) {
		_prepareGLState();
	}
	return outputFramebuffer != 0;
}

bool LibretroGLPresent(unsigned width, unsigned height) {
	/* The frontend binds its frame texture on unit zero. The compositor
	 * leaves its last input texture's unit active. */
	glActiveTexture(GL_TEXTURE0);
	uintptr_t framebuffer = hw.get_current_framebuffer();
	if (framebuffer > UINT_MAX) {
		return false;
	}
	glBindFramebuffer(GL_READ_FRAMEBUFFER, outputFramebuffer);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint) framebuffer);
	/* mGBA's first scanline is at y=0, matching top-left Libretro semantics. */
	glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	return true;
}

#endif
