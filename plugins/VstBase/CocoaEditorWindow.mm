/*
 * CocoaEditorWindow.mm - NativeEditorWindow for macOS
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

// TODO: This is a stub. It creates no window, and its GUI loop is a plain
// polling loop. It lets the host build, link and run headless.

#include "NativeEditorWindow.h"

#include <time.h>

#import <Cocoa/Cocoa.h>

namespace lmms
{

struct NativeEditorWindow::Impl
{
	NSWindow* window = nil;
};


NativeEditorWindow::NativeEditorWindow() :
	m_impl(std::make_unique<Impl>())
{
}


NativeEditorWindow::~NativeEditorWindow() = default;


void NativeEditorWindow::initPlatform()
{
}


bool NativeEditorWindow::create(const char*)
{
	return false;
}


void NativeEditorWindow::destroy()
{
	m_impl->window = nil;
}


bool NativeEditorWindow::exists() const
{
	return m_impl->window != nil;
}


void NativeEditorWindow::resize(int, int)
{
}


void NativeEditorWindow::show()
{
}


void NativeEditorWindow::hide()
{
}


bool NativeEditorWindow::isVisible() const
{
	return false;
}


std::intptr_t NativeEditorWindow::openValue() const
{
	return 0;
}


void* NativeEditorWindow::openHandle() const
{
	return nullptr;
}


void NativeEditorWindow::editorOpened()
{
}


void NativeEditorWindow::runLoop(const std::function<bool()>& onTick, const std::function<void()>&)
{
	struct timespec tim, tim2;
	tim.tv_sec = 0;
	tim.tv_nsec = 5000000;

	while (onTick())
	{
		nanosleep(&tim, &tim2);
	}
}

} // namespace lmms
