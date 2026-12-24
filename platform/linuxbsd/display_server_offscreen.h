/**************************************************************************/
/*  display_server_offscreen.h                                            */
/**************************************************************************/
/* Godot Agent fork: a display server that renders for real (OpenGL 3.3   */
/* via EGL surfaceless + pbuffer) without any window system. Intended for */
/* AI agents running in cloud sandboxes with no X11/Wayland/GPU.          */
/* MIT licensed, same as Godot Engine.                                    */
/**************************************************************************/

#pragma once

#if defined(EGL_ENABLED) && defined(GLES3_ENABLED)

#include "servers/display/display_server_headless.h"

#include "thirdparty/glad/glad/egl.h"

class DisplayServerOffscreen : public DisplayServerHeadless {
	GDSOFTCLASS(DisplayServerOffscreen, DisplayServerHeadless);

	EGLDisplay egl_display = EGL_NO_DISPLAY;
	EGLContext egl_context = EGL_NO_CONTEXT;
	EGLSurface egl_surface = EGL_NO_SURFACE;
	EGLConfig egl_config = nullptr;
	bool ok = false;
	Callable rect_changed_callback;

	Error _create_surface(const Size2i &p_size);

	static Vector<String> get_rendering_drivers_func();
	static DisplayServer *create_func(const String &p_rendering_driver, DisplayServerEnums::WindowMode p_mode, DisplayServerEnums::VSyncMode p_vsync_mode, uint32_t p_flags, const Vector2i *p_position, const Vector2i &p_resolution, int p_screen, DisplayServerEnums::Context p_context, int64_t p_parent_window, Error &r_error);

public:
	String get_name() const override { return "offscreen"; }

	int get_screen_count() const override { return 1; }
	Size2i screen_get_size(int p_screen = DisplayServerEnums::SCREEN_OF_MAIN_WINDOW) const override { return size; }
	Rect2i screen_get_usable_rect(int p_screen = DisplayServerEnums::SCREEN_OF_MAIN_WINDOW) const override { return Rect2i(Point2i(), size); }
	Vector<DisplayServerEnums::WindowID> get_window_list() const override;
	int window_get_current_screen(DisplayServerEnums::WindowID p_window = DisplayServerEnums::MAIN_WINDOW_ID) const override { return 0; }
	DisplayServerEnums::WindowMode window_get_mode(DisplayServerEnums::WindowID p_window = DisplayServerEnums::MAIN_WINDOW_ID) const override { return DisplayServerEnums::WINDOW_MODE_WINDOWED; }
	void window_set_rect_changed_callback(const Callable &p_callable, DisplayServerEnums::WindowID p_window = DisplayServerEnums::MAIN_WINDOW_ID) override;
	void window_set_size(const Size2i p_size, DisplayServerEnums::WindowID p_window = DisplayServerEnums::MAIN_WINDOW_ID) override;
	bool window_can_draw(DisplayServerEnums::WindowID p_window = DisplayServerEnums::MAIN_WINDOW_ID) const override { return ok; }
	bool can_any_window_draw() const override { return ok; }
	void swap_buffers() override;
	void release_rendering_thread() override;

	static void register_offscreen_driver();

	DisplayServerOffscreen(const Size2i &p_size, Error &r_error);
	~DisplayServerOffscreen();
};

#endif
