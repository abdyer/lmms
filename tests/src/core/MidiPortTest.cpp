/*
 * MidiPortTest.cpp - tests for the MIDI device connections of a track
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

#include <QDomDocument>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "AudioEngine.h"
#include "ConfigManager.h"
#include "Engine.h"
#include "FakeMidiClient.h"
#include "InstrumentTrack.h"
#include "MidiDummy.h"
#include "NotePlayHandle.h"
#include "ProjectJournal.h"
#include "Song.h"

using namespace lmms;

static const auto InA = QString("Fake A:In");
static const auto InB = QString("Fake B:In");
static const auto OutA = QString("Fake A:Out");
static const auto OutB = QString("Fake B:Out");

class MidiPortTest : public QObject
{
	Q_OBJECT
private:
	FakeMidiClient* m_midi = nullptr;

	//! Adds a track with no instrument. The MIDI input does not need one.
	static InstrumentTrack* addTrack(const QString& name)
	{
		auto* track = dynamic_cast<InstrumentTrack*>(Track::create(Track::Type::Instrument, Engine::getSong()));
		track->setName(name);
		Engine::projectJournal()->clearJournal();
		return track;
	}

	static InstrumentTrack* findTrack(const QString& name)
	{
		for (auto* track : Engine::getSong()->tracks())
		{
			if (track->name() == name) { return dynamic_cast<InstrumentTrack*>(track); }
		}
		return nullptr;
	}

	static void setAutomaticDevice(const QString& device)
	{
		ConfigManager::inst()->setValue("midi", "midiautoassign", device);
	}

	static MidiEvent noteOn(int key, int channel = 0) { return MidiEvent(MidiNoteOn, channel, key, 100); }
	static MidiEvent noteOff(int key, int channel = 0) { return MidiEvent(MidiNoteOff, channel, key, 0); }

	//! Puts in a driver with no device list
	static void useRawDriver()
	{
		Engine::audioEngine()->setMidiClient(new MidiDummy, MidiDummy::name());
	}

private slots:
	void initTestCase()
	{
		setAutomaticDevice("none");
		NotePlayHandleManager::init();
		Engine::init(true);
	}

	void cleanupTestCase()
	{
		Engine::destroy();
	}

	void init()
	{
		setAutomaticDevice("none");
		Engine::getSong()->clearProject();
		m_midi = new FakeMidiClient({InA, InB}, {OutA, OutB});
		Engine::audioEngine()->setMidiClient(m_midi, "Fake MIDI");
	}

	void engineGivesTheDeviceList()
	{
		QCOMPARE(Engine::audioEngine()->midiClientName(), QString("Fake MIDI"));
		QCOMPARE(Engine::audioEngine()->midiClient()->isRaw(), false);
		auto* port = addTrack("T")->midiPort();
		QCOMPARE(port->readablePorts().keys(), (QStringList{InA, InB}));
		QCOMPARE(port->writablePorts().keys(), (QStringList{OutA, OutB}));
	}

	void noteReachesOnlyTheConnectedTrack()
	{
		auto* track = addTrack("T");
		auto* other = addTrack("U");
		track->midiPort()->subscribeReadablePort(InA, true);
		QVERIFY(track->midiPort()->isReadable());
		auto notesOn = QSignalSpy(track, &InstrumentTrack::midiNoteOn);
		auto notesOff = QSignalSpy(track, &InstrumentTrack::midiNoteOff);
		auto otherNotesOn = QSignalSpy(other, &InstrumentTrack::midiNoteOn);

		m_midi->receive(InB, noteOn(60));
		QCOMPARE(notesOn.count(), 0);
		m_midi->receive(InA, noteOn(60));
		QCOMPARE(notesOn.count(), 1);
		m_midi->receive(InA, noteOff(60));
		QCOMPARE(notesOff.count(), 1);
		QCOMPARE(otherNotesOn.count(), 0);

		track->midiPort()->subscribeReadablePort(InA, false);
		m_midi->receive(InA, noteOn(61));
		QCOMPARE(notesOn.count(), 1);
	}

	void clientCanChangeWhileTracksAreConnected()
	{
		auto* track = addTrack("T");
		track->midiPort()->subscribeReadablePort(InA, true);
		useRawDriver();
		QVERIFY(Engine::audioEngine()->midiClient()->isRaw());
		track->midiPort()->subscribeReadablePort(InA, false);
		delete track;
		QVERIFY(addTrack("Raw")->midiPort()->readablePorts().isEmpty());
	}
};

QTEST_GUILESS_MAIN(MidiPortTest)
#include "MidiPortTest.moc"
