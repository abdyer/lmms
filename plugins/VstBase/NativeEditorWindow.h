/*
 * NativeEditorWindow.h - editor window and GUI loop of the native VST host
 *
 * This file is part of LMMS - https://lmms.io
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public
 * License along with this program (see COPYING); if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301 USA.
 *
 */

#ifndef LMMS_NATIVE_EDITOR_WINDOW_H
#define LMMS_NATIVE_EDITOR_WINDOW_H

#include <cstdint>
#include <functional>
#include <memory>

namespace lmms
{

/**
 * The top-level window that holds the editor of a VST plugin, and the GUI loop
 * of the host process. The native (non-Windows) host uses this class.
 *
 * Each windowing system has its own implementation file. CMake compiles only
 * the file for the target platform. This class does not send VST opcodes. The
 * caller sends them and uses openValue() and openHandle() for effEditOpen.
 */
class NativeEditorWindow
{
public:
	NativeEditorWindow();
	~NativeEditorWindow();

	NativeEditorWindow(const NativeEditorWindow&) = delete;
	NativeEditorWindow& operator=(const NativeEditorWindow&) = delete;

	//! Prepares the windowing system. Call this one time from main(), before
	//! the process starts other threads.
	static void initPlatform();

	//! Creates the window with the given title. The window is not visible.
	bool create(const char* title);

	//! Destroys the window. Call this after effEditClose.
	void destroy();

	bool exists() const;

	//! Sets the size of the area that the plugin editor uses.
	void resize(int width, int height);

	void show();
	void hide();
	bool isVisible() const;

	//! The value argument for effEditOpen.
	std::intptr_t openValue() const;

	//! The pointer argument for effEditOpen.
	void* openHandle() const;

	//! Call this after effEditOpen. Some windowing systems must do more
	//! setup after the plugin attaches its editor to the window.
	void editorOpened();

	//! Runs the GUI loop on the main thread. The loop calls onTick
	//! approximately every 5 ms, and stops after onTick returns false. The
	//! loop calls onClose when the user closes the window. The loop runs
	//! also when there is no window.
	void runLoop(const std::function<bool()>& onTick, const std::function<void()>& onClose);

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace lmms

#endif // LMMS_NATIVE_EDITOR_WINDOW_H
