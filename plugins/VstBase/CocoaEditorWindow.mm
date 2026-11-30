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

#include "NativeEditorWindow.h"

#import <Cocoa/Cocoa.h>

namespace
{

//! The time between two calls of onTick, in seconds
constexpr double TickInterval = 0.005;


//! Starts NSApplication as an accessory app: it has no Dock icon and no menu
//! bar. The host calls this only when it makes a window, so a headless host
//! does not start NSApplication.
void startApplication()
{
	static bool started = false;
	if (started) { return; }
	started = true;

	[NSApplication sharedApplication];
	[NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
}


//! Makes NSApp.run return. stop: has an effect only after NSApp processes an
//! event, so post an empty event after it.
void stopApplication()
{
	[NSApp stop:nil];
	[NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
				location:NSZeroPoint
				modifierFlags:0
				timestamp:0
				windowNumber:0
				context:nil
				subtype:0
				data1:0
				data2:0]
		atStart:YES];
}

} // namespace


//! Hides the window when the user clicks the close button. The editor stays
//! open, so the window can show again.
@interface LmmsEditorWindowDelegate : NSObject <NSWindowDelegate>
@property (nonatomic) std::function<void()> onClose;
@end

@implementation LmmsEditorWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender
{
	if (self.onClose) { self.onClose(); }
	else { [sender orderOut:nil]; }
	return NO;
}
@end


namespace lmms
{

struct NativeEditorWindow::Impl
{
	NSWindow* window = nil;
	LmmsEditorWindowDelegate* delegate = nil;
	bool shownBefore = false;
};


NativeEditorWindow::NativeEditorWindow() :
	m_impl(std::make_unique<Impl>())
{
}


NativeEditorWindow::~NativeEditorWindow() = default;


void NativeEditorWindow::initPlatform()
{
	// Nothing to do. create() starts NSApplication, because the host knows
	// only later if it is headless.
}


bool NativeEditorWindow::create(const char* title)
{
	@autoreleasepool
	{
		startApplication();

		Impl& d = *m_impl;
		d.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 400)
			styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
			backing:NSBackingStoreBuffered
			defer:NO];
		if (d.window == nil) { return false; }

		d.window.releasedWhenClosed = NO;
		d.window.title = [NSString stringWithUTF8String:title] ?: @"";
		d.delegate = [LmmsEditorWindowDelegate new];
		d.window.delegate = d.delegate;
		return true;
	}
}


void NativeEditorWindow::destroy()
{
	@autoreleasepool
	{
		Impl& d = *m_impl;
		if (d.window == nil) { return; }

		[d.window orderOut:nil];
		d.window.delegate = nil;
		d.window = nil;
		d.delegate = nil;
		d.shownBefore = false;
	}
}


bool NativeEditorWindow::exists() const
{
	return m_impl->window != nil;
}


void NativeEditorWindow::resize(int width, int height)
{
	NSWindow* window = m_impl->window;
	if (window == nil || width <= 0 || height <= 0) { return; }

	auto resizeWindow = ^{
		// Keep the title bar where it is. The origin of a Cocoa window is
		// its bottom-left corner.
		const NSRect old = window.frame;
		NSRect frame = [window frameRectForContentRect:NSMakeRect(0, 0, width, height)];
		frame.origin = NSMakePoint(old.origin.x, NSMaxY(old) - frame.size.height);
		[window setFrame:frame display:YES];
	};

	// AppKit works only on the main thread. Plugins send
	// audioMasterSizeWindow from the main thread, but do not trust that.
	if (NSThread.isMainThread) { resizeWindow(); }
	else { dispatch_async(dispatch_get_main_queue(), resizeWindow); }
}


void NativeEditorWindow::show()
{
	@autoreleasepool
	{
		Impl& d = *m_impl;
		NSWindow* window = d.window;
		if (window == nil) { return; }

		// Center the window when it shows for the first time, after the
		// plugin has set its size
		if (!d.shownBefore)
		{
			[window center];
			d.shownBefore = true;
		}

		if (window.miniaturized) { [window deminiaturize:nil]; }
		// The host is an accessory app and usually is not active. Then
		// makeKeyAndOrderFront: puts the window behind the windows of the
		// active app (LMMS), so also order it to the front. This does not
		// activate the host.
		[window makeKeyAndOrderFront:nil];
		[window orderFrontRegardless];
	}
}


void NativeEditorWindow::hide()
{
	@autoreleasepool
	{
		[m_impl->window orderOut:nil];
	}
}


bool NativeEditorWindow::isVisible() const
{
	NSWindow* window = m_impl->window;
	return window != nil && (window.visible || window.miniaturized);
}


std::intptr_t NativeEditorWindow::openValue() const
{
	return 0;
}


void* NativeEditorWindow::openHandle() const
{
	return (__bridge void*)m_impl->window.contentView;
}


void NativeEditorWindow::editorOpened()
{
}


void NativeEditorWindow::runLoop(const std::function<bool()>& onTick, const std::function<void()>& onClose)
{
	Impl& d = *m_impl;

	if (NSApp == nil || d.window == nil)
	{
		// Headless, or the plugin has no editor. Do not start NSApplication,
		// but run the main run loop: some plugins (JUCE, for example) use it
		// for their own messages.
		while (true)
		{
			@autoreleasepool
			{
				if (!onTick()) { break; }
				CFRunLoopRunInMode(kCFRunLoopDefaultMode, TickInterval, false);
			}
		}
		return;
	}

	d.delegate.onClose = onClose;

	// Use the common modes, so that the timer also fires while a menu is
	// open or the user drags the window.
	NSTimer* timer = [NSTimer timerWithTimeInterval:TickInterval repeats:YES block:^(NSTimer* t) {
		@autoreleasepool
		{
			if (!onTick())
			{
				[t invalidate];
				stopApplication();
			}
		}
	}];
	[NSRunLoop.mainRunLoop addTimer:timer forMode:NSRunLoopCommonModes];

	[NSApp run];

	if (d.delegate) { d.delegate.onClose = nullptr; }
}

} // namespace lmms
