/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifdef BUILD_LIBRETRO_GL

#include "libretro-gl.h"

#include <mgba/internal/gba/renderers/gl.h>

#define LIBRETRO_GL_MAX_SCALE 16

enum GbaRenderer {
	GBA_RENDERER_AUTO,
	GBA_RENDERER_SOFTWARE,
	GBA_RENDERER_OPENGL
};

struct LibretroGLFunctions libretroGL;

static struct retro_hw_render_callback hw;
static struct mCore* gbaCore;
static retro_log_printf_t logMessage;
static unsigned scale;
static unsigned maxScale;
static unsigned pendingScale;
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

static enum GbaRenderer _readRenderer(retro_environment_t environment) {
	struct retro_variable variable = { .key = "mgba_gba_renderer" };
	if (environment(RETRO_ENVIRONMENT_GET_VARIABLE, &variable) && variable.value) {
		if (!strcmp(variable.value, "software")) {
			return GBA_RENDERER_SOFTWARE;
		}
		if (!strcmp(variable.value, "opengl")) {
			return GBA_RENDERER_OPENGL;
		}
	}
	return GBA_RENDERER_AUTO;
}

static unsigned _readScale(retro_environment_t environment) {
	struct retro_variable variable = { .key = "mgba_gba_resolution" };
	if (!environment(RETRO_ENVIRONMENT_GET_VARIABLE, &variable) || !variable.value) {
		return 0;
	}
	char* end;
	long requested = strtol(variable.value, &end, 10);
	if (end == variable.value || *end || requested < 1 || requested > LIBRETRO_GL_MAX_SCALE) {
		return 0;
	}
	return requested;
}

bool LibretroGLUpdateOptionsDisplay(retro_environment_t environment, bool force) {
	static bool resolutionVisible = true;
	struct retro_core_option_display display = {
		.key = "mgba_gba_resolution",
		.visible = maxScale || _readRenderer(environment) != GBA_RENDERER_SOFTWARE,
	};
	if ((!force && display.visible == resolutionVisible) || !environment(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display)) {
		return false;
	}
	resolutionVisible = display.visible;
	return true;
}

void LibretroGLLoad(struct mCore* core, retro_environment_t environment, retro_log_printf_t logger) {
	if (core->platform(core) != mPLATFORM_GBA) {
		return;
	}

	enum GbaRenderer renderer = _readRenderer(environment);
	unsigned requested = _readScale(environment);
	if (renderer == GBA_RENDERER_SOFTWARE || (renderer == GBA_RENDERER_AUTO && requested < 2)) {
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
	scale = requested ? requested : 1;
	maxScale = scale;
}

void LibretroGLUnload(void) {
	_contextDestroy();
	scale = 0;
	maxScale = 0;
	pendingScale = 0;
	gbaCore = NULL;
	logMessage = NULL;
}

unsigned LibretroGLMaxScale(void) {
	return maxScale ? maxScale : 1;
}

void LibretroGLUpdateScale(retro_environment_t environment) {
	if (maxScale) {
		pendingScale = _readScale(environment);
	}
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

static bool _supportsScale(unsigned targetScale) {
	GLint maxTexture = 0;
	GLint maxViewport[2] = { 0, 0 };
	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
	glGetIntegerv(GL_MAX_VIEWPORT_DIMS, maxViewport);
	int width = GBA_VIDEO_HORIZONTAL_PIXELS * targetScale;
	int height = GBA_VIDEO_VERTICAL_PIXELS * targetScale;
	return maxTexture >= width && maxTexture >= height && maxViewport[0] >= width && maxViewport[1] >= height;
}

static bool _createRenderer(unsigned targetScale) {
	if (!_loadFunctions() || !_supportsScale(targetScale)) {
		return false;
	}

	_prepareGLState();
	glGenTextures(1, &outputTexture);
	if (!outputTexture) {
		return false;
	}
	gbaCore->setVideoGLTex(gbaCore, outputTexture);
	mCoreConfigSetIntValue(&gbaCore->config, "videoScale", targetScale);
	mCoreConfigSetIntValue(&gbaCore->config, "hwaccelVideo", 1);
	gbaCore->reloadConfigOption(gbaCore, "hwaccelVideo", NULL);
	outputFramebuffer = GBACoreGLFramebuffer(gbaCore);
	if (!outputFramebuffer) {
		_releaseRenderer(true);
		return false;
	}
	return true;
}

static bool _applyScale(retro_environment_t environment, unsigned requested) {
	if (!_supportsScale(requested)) {
		return false;
	}
	if (requested > maxScale) {
		struct retro_system_av_info info;
		retro_get_system_av_info(&info);
		info.geometry.max_width = GBA_VIDEO_HORIZONTAL_PIXELS * requested;
		info.geometry.max_height = GBA_VIDEO_VERTICAL_PIXELS * requested;
		/* This call can synchronously replace the context. Keep the last
		 * working scale until the new renderer or attachments are ready. */
		if (!environment(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info)) {
			return false;
		}
		maxScale = requested;
		if (contextPending) {
			contextPending = false;
			if (!_createRenderer(requested)) {
				_createRenderer(scale);
				return false;
			}
			scale = requested;
			return true;
		}
		if (!outputFramebuffer) {
			pendingScale = requested;
			return true;
		}
	}

	_prepareGLState();
	GLuint texture = 0;
	glGenTextures(1, &texture);
	if (!texture || !GBACoreGLResize(gbaCore, requested, texture)) {
		glDeleteTextures(1, &texture);
		return false;
	}
	glDeleteTextures(1, &outputTexture);
	outputTexture = texture;
	outputFramebuffer = GBACoreGLFramebuffer(gbaCore);
	scale = requested;
	return true;
}

bool LibretroGLPrepare(retro_environment_t environment, bool skipFrame) {
	if (skipFrame) {
		return outputFramebuffer != 0;
	}
	if (contextPending && scale) {
		contextPending = false;
		if (!_createRenderer(scale) && logMessage) {
			logMessage(RETRO_LOG_WARN, "Could not initialize the GBA OpenGL renderer. Using software rendering.\n");
		}
	} else if (outputFramebuffer) {
		_prepareGLState();
	}
	if (outputFramebuffer && pendingScale && !GBACoreGLFramePending(gbaCore)) {
		unsigned requested = pendingScale;
		pendingScale = 0;
		if (requested != scale && !_applyScale(environment, requested) && logMessage) {
			logMessage(RETRO_LOG_WARN, "Could not change the GBA OpenGL resolution to %ux.\n", requested);
		}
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
