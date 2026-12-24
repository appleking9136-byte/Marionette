/**************************************************************************/
/*  display_server_offscreen.cpp                                          */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#include "display_server_offscreen.h"

#if defined(EGL_ENABLED) && defined(GLES3_ENABLED)

#include "core/config/project_settings.h"
#include "drivers/gles3/rasterizer_gles3.h"

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

Vector<String> DisplayServerOffscreen::get_rendering_drivers_func() {
	Vector<String> drivers;
	drivers.push_back("opengl3");
	return drivers;
}

DisplayServer *DisplayServerOffscreen::create_func(const String &p_rendering_driver, DisplayServerEnums::WindowMode p_mode, DisplayServerEnums::VSyncMode p_vsync_mode, uint32_t p_flags, const Vector2i *p_position, const Vector2i &p_resolution, int p_screen, DisplayServerEnums::Context p_context, int64_t p_parent_window, Error &r_error) {
	Size2i res = p_resolution;
	if (res.x <= 0 || res.y <= 0) {
		res = Size2i(1280, 720);
	}
	DisplayServerOffscreen *ds = memnew(DisplayServerOffscreen(res, r_error));
	if (r_error != OK) {
		memdelete(ds);
		return nullptr;
	}
	return ds;
}

void DisplayServerOffscreen::register_offscreen_driver() {
	register_create_function("offscreen", create_func, get_rendering_drivers_func);
}

Vector<DisplayServerEnums::WindowID> DisplayServerOffscreen::get_window_list() const {
	Vector<DisplayServerEnums::WindowID> l;
	l.push_back(DisplayServerEnums::MAIN_WINDOW_ID);
	return l;
}

Error DisplayServerOffscreen::_create_surface(const Size2i &p_size) {
	if (egl_surface != EGL_NO_SURFACE) {
		eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		eglDestroySurface(egl_display, egl_surface);
		egl_surface = EGL_NO_SURFACE;
	}
	const EGLint attribs[] = { EGL_WIDTH, MAX(1, p_size.x), EGL_HEIGHT, MAX(1, p_size.y), EGL_NONE };
	egl_surface = eglCreatePbufferSurface(egl_display, egl_config, attribs);
	ERR_FAIL_COND_V_MSG(egl_surface == EGL_NO_SURFACE, ERR_CANT_CREATE, vformat("Offscreen: eglCreatePbufferSurface failed (0x%x).", eglGetError()));
	ERR_FAIL_COND_V_MSG(!eglMakeCurrent(egl_display, egl_surface, egl_surface, egl_context), ERR_CANT_CREATE, "Offscreen: eglMakeCurrent failed.");
	size = p_size;
	return OK;
}

void DisplayServerOffscreen::window_set_size(const Size2i p_size, DisplayServerEnums::WindowID p_window) {
	if (p_size == size || p_size.x <= 0 || p_size.y <= 0) {
		return;
	}
	if (ok) {
		_create_surface(p_size);
	} else {
		size = p_size;
	}
	if (rect_changed_callback.is_valid()) {
		rect_changed_callback.call(Rect2i(Point2i(), size));
	}
}

void DisplayServerOffscreen::window_set_rect_changed_callback(const Callable &p_callable, DisplayServerEnums::WindowID p_window) {
	rect_changed_callback = p_callable;
}

void DisplayServerOffscreen::swap_buffers() {
	if (ok) {
		eglSwapBuffers(egl_display, egl_surface);
	}
}

void DisplayServerOffscreen::release_rendering_thread() {
	if (ok) {
		eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	}
}

DisplayServerOffscreen::DisplayServerOffscreen(const Size2i &p_size, Error &r_error) {
	r_error = ERR_UNAVAILABLE;
	size = p_size;

	if (!gladLoaderLoadEGL(EGL_NO_DISPLAY)) {
		ERR_PRINT("Offscreen: could not load libEGL.");
		return;
	}
	if (GLAD_EGL_EXT_platform_base && eglGetPlatformDisplayEXT) {
		egl_display = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
	} else if (eglGetPlatformDisplay) {
		egl_display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
	}
	if (egl_display == EGL_NO_DISPLAY) {
		ERR_PRINT("Offscreen: EGL_MESA_platform_surfaceless is not available.");
		return;
	}
	EGLint major = 0, minor = 0;
	if (!eglInitialize(egl_display, &major, &minor)) {
		ERR_PRINT("Offscreen: eglInitialize failed.");
		return;
	}
	gladLoaderLoadEGL(egl_display);

	if (!eglBindAPI(EGL_OPENGL_API)) {
		ERR_PRINT("Offscreen: eglBindAPI(EGL_OPENGL_API) failed.");
		return;
	}

	const EGLint cfg_attribs[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8,
		EGL_DEPTH_SIZE, 24,
		EGL_NONE
	};
	EGLConfig configs[64];
	EGLint num = 0;
	if (!eglChooseConfig(egl_display, cfg_attribs, configs, 64, &num) || num < 1) {
		ERR_PRINT("Offscreen: no suitable EGL config.");
		return;
	}
	// Prefer plain RGBA8 (EGL sorts deeper colour formats first).
	egl_config = configs[0];
	for (int i = 0; i < num; i++) {
		EGLint r = 0, a = 0;
		eglGetConfigAttrib(egl_display, configs[i], EGL_RED_SIZE, &r);
		eglGetConfigAttrib(egl_display, configs[i], EGL_ALPHA_SIZE, &a);
		if (r == 8 && a == 8) {
			egl_config = configs[i];
			break;
		}
	}

	const EGLint ctx_attribs[] = {
		EGL_CONTEXT_MAJOR_VERSION, 3,
		EGL_CONTEXT_MINOR_VERSION, 3,
		EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
		EGL_NONE
	};
	egl_context = eglCreateContext(egl_display, egl_config, EGL_NO_CONTEXT, ctx_attribs);
	if (egl_context == EGL_NO_CONTEXT) {
		ERR_PRINT("Offscreen: could not create an OpenGL 3.3 core context.");
		return;
	}
	if (_create_surface(size) != OK) {
		return;
	}
	eglSwapInterval(egl_display, 0);

	ok = true;
	RasterizerGLES3::make_current(true);
	r_error = OK;
	print_verbose(vformat("Offscreen display server: EGL %d.%d, %dx%d.", major, minor, size.x, size.y));
}

DisplayServerOffscreen::~DisplayServerOffscreen() {
	if (egl_display != EGL_NO_DISPLAY) {
		eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		if (egl_surface != EGL_NO_SURFACE) {
			eglDestroySurface(egl_display, egl_surface);
		}
		if (egl_context != EGL_NO_CONTEXT) {
			eglDestroyContext(egl_display, egl_context);
		}
		eglTerminate(egl_display);
	}
}

#endif
