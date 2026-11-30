/*
 * X11EditorWindow.cpp - NativeEditorWindow for X11
 *
 * This file is part of LMMS - https://lmms.io
 *
 * X11 code partly taken from https://github.com/ekenberg/vstminihost:
 *      Copyright (c) 2012 Johan Ekenberg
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

#include "NativeEditorWindow.h"

#include <time.h>

#include <X11/X.h>
#include <X11/Xlib.h>
#include <X11/Xos.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>

namespace lmms
{

struct NativeEditorWindow::Impl
{
	Display* display = nullptr;
	Window window = 0;
	Atom wmDeleteMessage = 0;
	bool visible = false;
};


NativeEditorWindow::NativeEditorWindow() :
	m_impl(std::make_unique<Impl>())
{
}


NativeEditorWindow::~NativeEditorWindow() = default;


void NativeEditorWindow::initPlatform()
{
	XInitThreads();
}


bool NativeEditorWindow::create(const char* title)
{
	Impl& d = *m_impl;

	if (d.display == nullptr)
	{
		d.display = XOpenDisplay(nullptr);
	}
	d.window = XCreateSimpleWindow(d.display, DefaultRootWindow(d.display), 0, 0, 400, 400, 0, 0, 0);

	d.wmDeleteMessage = XInternAtom(d.display, "WM_DELETE_WINDOW", false);
	XSetWMProtocols(d.display, d.window, &d.wmDeleteMessage, 1);

	// make tool window
	Atom prop_atom = XInternAtom(d.display, "_NET_WM_WINDOW_TYPE", False);
	Atom val_atom = XInternAtom(d.display, "_NET_WM_WINDOW_TYPE_DIALOG", False);
	XChangeProperty(d.display, d.window, prop_atom, XA_ATOM, 32, PropModeReplace, (unsigned char *)&val_atom, 1);

	// change name
	XStoreName(d.display, d.window, title);

	return true;
}


void NativeEditorWindow::destroy()
{
	Impl& d = *m_impl;

	if (d.display)
	{
		XCloseDisplay(d.display);
	}
	d.display = nullptr;
	d.window = 0;
}


bool NativeEditorWindow::exists() const
{
	return m_impl->window != 0;
}


void NativeEditorWindow::resize(int width, int height)
{
	XResizeWindow(m_impl->display, m_impl->window,
		static_cast<unsigned int>(width), static_cast<unsigned int>(height));
	XFlush(m_impl->display);
}


void NativeEditorWindow::show()
{
	Impl& d = *m_impl;

	if (!d.visible)
	{
		XMapWindow(d.display, d.window);
		XFlush(d.display);
		d.visible = true;
	}
}


void NativeEditorWindow::hide()
{
	Impl& d = *m_impl;

	if (d.visible)
	{
		XUnmapWindow(d.display, d.window);
		XFlush(d.display);
		d.visible = false;
	}
}


bool NativeEditorWindow::isVisible() const
{
	return m_impl->visible;
}


std::intptr_t NativeEditorWindow::openValue() const
{
	return reinterpret_cast<std::intptr_t>(m_impl->display);
}


void* NativeEditorWindow::openHandle() const
{
	return reinterpret_cast<void*>(m_impl->window);
}


void NativeEditorWindow::editorOpened()
{
	// Select the events only after the plugin attached its editor
	XSelectInput(m_impl->display, m_impl->window, SubstructureNotifyMask | ButtonPressMask | ButtonReleaseMask
			| ButtonMotionMask | ExposureMask | KeyPressMask);
}


void NativeEditorWindow::runLoop(const std::function<bool()>& onTick, const std::function<void()>& onClose)
{
	struct timespec tim, tim2;
	tim.tv_sec = 0;
	tim.tv_nsec = 5000000;

	XEvent e;
	while (true)
	{
		// Read the display on each pass, because onTick and onClose can change it
		Display* display = m_impl->display;
		if (display && XPending(display) > 0)
		{
			XNextEvent(display, &e);

			if (e.type == ClientMessage && static_cast<Atom>(e.xclient.data.l[0]) == m_impl->wmDeleteMessage)
			{
				onClose();
			}
		}

		const bool keepRunning = onTick();

		nanosleep(&tim, &tim2);

		if (!keepRunning)
		{
			break;
		}
	}
}

} // namespace lmms
