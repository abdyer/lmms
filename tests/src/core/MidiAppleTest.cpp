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

#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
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
private:
	QTemporaryDir m_dir;

	//! Writes a shell script that does the given commands and makes it executable
	QString script(const QString& name, const QString& commands)
	{
		const auto path = m_dir.filePath(name);
		auto file = QFile{path};
		file.open(QIODevice::WriteOnly);
		file.write(("#!/bin/sh\n" + commands + "\n").toUtf8());
		file.close();
		file.setPermissions(file.permissions() | QFile::ExeOwner);
		return path;
	}

	QString marker() const { return m_dir.filePath("helper-ran"); }

private slots:
	void cleanup()
	{
		MidiApple::setHelperProgram({});
		QFile::remove(marker());
	}

	void helperRunsWithHelperArgument()
	{
		const auto helper = script("helper", QString("echo \"$@\" > '%1'").arg(marker()));
		QVERIFY(MidiApple::runHelper(helper, 3000));
		auto file = QFile{marker()};
		QVERIFY(file.open(QIODevice::ReadOnly));
		QCOMPARE(file.readAll().trimmed(), QByteArray{MidiApple::HelperArgument});
	}

	void helperWithErrorGivesFalse()
	{
		QVERIFY(!MidiApple::runHelper(script("failing", "exit 1"), 3000));
	}

	void missingHelperGivesFalse()
	{
		QVERIFY(!MidiApple::runHelper(m_dir.filePath("no-such-helper"), 3000));
	}

	void hangingHelperIsStoppedAtTimeout()
	{
		auto timer = QElapsedTimer{};
		timer.start();
		QVERIFY(!MidiApple::runHelper(script("hanging", "sleep 30"), 200));
		QVERIFY(timer.elapsed() < 5000);
	}

	void helperRunsBeforeTheClientIsMade()
	{
		MidiApple::setHelperProgram(script("helper", QString("touch '%1'").arg(marker())));
		auto helperRanFirst = false;
		const auto create = [&](MIDIClientRef* client) {
			helperRanFirst = QFile::exists(marker());
			*client = 0;
			return ServerGoneStatus;
		};
		auto midi = MidiApple{*Engine::audioEngine(), create};
		QVERIFY(helperRanFirst);
	}

	void noHelperProgramRunsNoHelper()
	{
		auto calls = 0;
		const auto create = [&](MIDIClientRef* client) {
			++calls;
			*client = 0;
			return ServerGoneStatus;
		};
		auto midi = MidiApple{*Engine::audioEngine(), create};
		QCOMPARE(calls, 1);
		QVERIFY(!QFile::exists(marker()));
	}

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
