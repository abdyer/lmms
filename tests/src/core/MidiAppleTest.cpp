/*
 * MidiAppleTest.cpp - tests for the start of the CoreMIDI client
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

#include <QtTest>

#include "ConfigManager.h"
#include "Engine.h"
#include "MidiApple.h"
#include "NotePlayHandle.h"

using namespace lmms;

//! The status that CoreMIDI gave when its server did its idle exit during
//! the first call of the process
constexpr auto ServerGoneStatus = OSStatus{-304};

class MidiAppleTest : public QObject
{
	Q_OBJECT
private slots:
	void initTestCase()
	{
		ConfigManager::inst()->setValue("midi", "midiautoassign", "none");
		NotePlayHandleManager::init();
		Engine::init(true);
	}

	void cleanupTestCase()
	{
		Engine::destroy();
	}

	void failedClientGivesNoDevicesAndAnError()
	{
		auto calls = 0;
		const auto failingCreate = [&calls](MIDIClientRef* client) {
			++calls;
			*client = 0;
			return ServerGoneStatus;
		};
		auto midi = MidiApple{*Engine::audioEngine(), failingCreate};
		QCOMPARE(calls, 1);
		QVERIFY(midi.readablePorts().isEmpty());
		QVERIFY(midi.writablePorts().isEmpty());
		QVERIFY(midi.driverError().contains("-304"));
		QVERIFY(midi.driverError().contains("restart LMMS"));
	}
};

QTEST_GUILESS_MAIN(MidiAppleTest)
#include "MidiAppleTest.moc"
