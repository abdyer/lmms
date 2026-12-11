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

	//! Gives the MIDI port settings that a save of the track writes
	static QDomElement savedPort(InstrumentTrack* track)
	{
		static QDomDocument doc;
		doc = QDomDocument{};
		auto root = doc.createElement("root");
		doc.appendChild(root);
		return track->saveState(doc, root).elementsByTagName("midiport").at(0).toElement();
	}

	static QString savedInputs(InstrumentTrack* track) { return savedPort(track).attribute("inports"); }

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

	void saveKeepsChoiceOfAutomaticDevice()
	{
		setAutomaticDevice(InA);
		auto* pad = addTrack("Pad");
		auto* acid = addTrack("Acid"); // takes the automatic device
		pad->midiPort()->subscribeReadablePort(InA, true);

		// A save, an autosave and an undo checkpoint all write the state of the track
		QCOMPARE(savedInputs(pad), InA);
		QCOMPARE(savedInputs(acid), QString());
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});
		QCOMPARE(m_midi->inputsOf(acid->midiPort()), QStringList{InA});
		pad->addJournalCheckPoint();
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});

		// The track with the focus writes its choice, also when the same device is the automatic one
		pad->autoAssignMidiDevice(true);
		QCOMPARE(savedInputs(pad), InA);
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});
	}

	void automaticAssignmentFollowsTheFocus()
	{
		setAutomaticDevice(InA);
		auto* first = addTrack("First");
		QCOMPARE(m_midi->inputsOf(first->midiPort()), QStringList{InA});
		QVERIFY(first->midiPort()->isAutomaticallyAssigned());
		QCOMPARE(first->midiPort()->automaticReadablePort(), InA);
		QVERIFY(first->midiPort()->chosenReadablePorts().isEmpty());

		auto* second = addTrack("Second");
		QVERIFY(m_midi->inputsOf(first->midiPort()).isEmpty());
		QVERIFY(!first->midiPort()->isAutomaticallyAssigned());
		QCOMPARE(m_midi->inputsOf(second->midiPort()), QStringList{InA});
		delete second;
		first->autoAssignMidiDevice(true);
		QCOMPARE(m_midi->inputsOf(first->midiPort()), QStringList{InA});
	}

	void choiceStaysWhenTheFocusMoves()
	{
		setAutomaticDevice(InA);
		auto* pad = addTrack("Pad");
		auto* acid = addTrack("Acid");
		pad->midiPort()->subscribeReadablePort(InA, true);
		pad->autoAssignMidiDevice(true);
		QVERIFY(m_midi->inputsOf(acid->midiPort()).isEmpty());
		acid->autoAssignMidiDevice(true);
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});
		QCOMPARE(m_midi->inputsOf(acid->midiPort()), QStringList{InA});
	}

	void automaticDeviceCanBecomeAChoice()
	{
		setAutomaticDevice(InA);
		auto* pad = addTrack("Pad"); // has the device automatically
		pad->midiPort()->subscribeReadablePort(InA, true);
		QCOMPARE(pad->midiPort()->chosenReadablePorts(), QStringList{InA});
		QVERIFY(pad->midiPort()->isAutomaticallyAssigned());
		addTrack("Acid");
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});
	}

	void removalOfAChoiceKeepsTheAutomaticConnection()
	{
		setAutomaticDevice(InA);
		auto* pad = addTrack("Pad");
		pad->midiPort()->chooseReadablePort(InA, true);
		pad->midiPort()->chooseReadablePort(InA, false);
		QVERIFY(pad->midiPort()->chosenReadablePorts().isEmpty());
		QVERIFY(pad->midiPort()->isAutomaticallyAssigned());
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});
		addTrack("Acid");
		QVERIFY(m_midi->inputsOf(pad->midiPort()).isEmpty());
	}

	void menuCanDisconnectTheAutomaticDevice()
	{
		setAutomaticDevice(InA);
		auto* pad = addTrack("Pad");
		// The GUI menu uses this call
		pad->midiPort()->subscribeReadablePort(InA, false);
		QVERIFY(m_midi->inputsOf(pad->midiPort()).isEmpty());
		QVERIFY(!pad->midiPort()->isAutomaticallyAssigned());
		pad->midiPort()->subscribeReadablePort(InA, true);
		addTrack("Acid");
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});
	}

	void loadMarksTheSavedDeviceAsAChoice()
	{
		setAutomaticDevice(InA);
		QTemporaryDir dir;
		const auto file = dir.filePath("p.mmp");
		addTrack("Pad")->midiPort()->subscribeReadablePort(InA, true);
		QVERIFY(Engine::getSong()->saveProjectFile(file));
		Engine::getSong()->loadProject(file);
		auto* pad = findTrack("Pad"); // has the device automatically before its settings load
		QVERIFY(pad);
		QCOMPARE(pad->midiPort()->chosenReadablePorts(), QStringList{InA});
		addTrack("Acid");
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});
	}

	void cloneKeepsTheChoice()
	{
		setAutomaticDevice(InA);
		auto* pad = addTrack("Pad");
		pad->midiPort()->subscribeReadablePort(InA, true);
		auto* clone = dynamic_cast<InstrumentTrack*>(pad->clone());
		addTrack("Acid");
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InA});
		QCOMPARE(m_midi->inputsOf(clone->midiPort()), QStringList{InA});
	}

	void automaticDeviceCanChangeInTheSettings()
	{
		setAutomaticDevice(InA);
		auto* pad = addTrack("Pad");
		setAutomaticDevice(InB);
		pad->autoAssignMidiDevice(true);
		QCOMPARE(m_midi->inputsOf(pad->midiPort()), QStringList{InB});
		setAutomaticDevice("none");
		addTrack("Acid");
		QVERIFY(m_midi->inputsOf(pad->midiPort()).isEmpty());
	}

	void rawDriverTurnsOffOnlyWhatItTurnedOn()
	{
		useRawDriver();
		setAutomaticDevice(InA); // with a raw driver, each value but "none" is the same
		auto* chosen = addTrack("Chosen");
		addTrack("Other");
		QVERIFY(!chosen->midiPort()->isReadable());
		chosen->midiPort()->setReadable(true);
		auto* focused = addTrack("Focused");
		QVERIFY(focused->midiPort()->isReadable());

		// A save does not change the switch, and writes it only if the user turned it on
		QCOMPARE(savedPort(chosen).attribute("readable").toInt(), 1);
		QCOMPARE(savedPort(focused).attribute("readable").toInt(), 0);
		QVERIFY(chosen->midiPort()->isReadable());
		QVERIFY(focused->midiPort()->isReadable());

		chosen->autoAssignMidiDevice(true);
		QVERIFY(!focused->midiPort()->isReadable());
		QCOMPARE(savedPort(chosen).attribute("readable").toInt(), 1);
		focused->autoAssignMidiDevice(true);
		QVERIFY(chosen->midiPort()->isReadable());
	}

	void automaticAssignmentTakesNoUndoStep()
	{
		for (const bool raw : {false, true})
		{
			if (raw) { useRawDriver(); }
			setAutomaticDevice("none");
			auto* track = addTrack("T");
			auto* other = addTrack("U");
			setAutomaticDevice(InA);
			track->autoAssignMidiDevice(true);
			other->autoAssignMidiDevice(true);
			QVERIFY(other->midiPort()->isReadable());
			QVERIFY(!Engine::projectJournal()->canUndo());
		}
	}

	void rawDriverLoadsTheSwitchAsAChoice()
	{
		useRawDriver();
		setAutomaticDevice(InA);
		auto* pad = addTrack("Pad");
		addTrack("Acid");
		pad->midiPort()->setReadable(true);
		auto* clone = dynamic_cast<InstrumentTrack*>(pad->clone());
		QVERIFY(clone->midiPort()->isAutomaticallyAssigned());
		addTrack("Other");
		QVERIFY(clone->midiPort()->isReadable());
	}

	void restoreDisconnectsDevices()
	{
		auto* track = addTrack("T");
		auto* port = track->midiPort();
		port->subscribeReadablePort(InA, true);
		port->subscribeWritablePort(OutA, true);
		Engine::projectJournal()->clearJournal();
		track->addJournalCheckPoint();
		port->subscribeReadablePort(InA, false);
		port->subscribeReadablePort(InB, true);
		port->subscribeWritablePort(OutA, false);
		port->subscribeWritablePort(OutB, true);

		Engine::projectJournal()->undo();
		QCOMPARE(m_midi->inputsOf(port), QStringList{InA});
		QCOMPARE(m_midi->outputsOf(port), QStringList{OutA});
		Engine::projectJournal()->redo();
		QCOMPARE(m_midi->inputsOf(port), QStringList{InB});
		QCOMPARE(m_midi->outputsOf(port), QStringList{OutB});
	}

	void commaInADeviceNameSurvivesSaveAndLoad()
	{
		const auto comma = QString("Acme, Inc:In");
		const auto commaOut = QString("Acme, Inc:Out");
		m_midi = new FakeMidiClient({InA, comma, InB, "Inc:In"}, {OutA, commaOut});
		Engine::audioEngine()->setMidiClient(m_midi, "Fake MIDI");
		auto* port = addTrack("T")->midiPort();
		port->subscribeReadablePort(comma, true);
		port->subscribeReadablePort(InB, true);
		port->subscribeWritablePort(commaOut, true);

		QTemporaryDir dir;
		const auto file = dir.filePath("p.mmp");
		QVERIFY(Engine::getSong()->saveProjectFile(file));
		Engine::getSong()->loadProject(file);
		port = findTrack("T")->midiPort();
		QCOMPARE(m_midi->inputsOf(port), (QStringList{comma, InB}));
		QCOMPARE(m_midi->outputsOf(port), QStringList{commaOut});
	}

	void fileFormatOfDevicesDoesNotChange()
	{
		auto* track = addTrack("T");
		track->midiPort()->subscribeReadablePort(InA, true);
		track->midiPort()->subscribeReadablePort(InB, true);
		QCOMPARE(savedInputs(track), QString("Fake A:In,Fake B:In"));
	}

	void restoreDoesNotChangeTheAutomaticConnection()
	{
		setAutomaticDevice(InA);
		auto* track = addTrack("T");
		auto* other = addTrack("U");
		auto* port = track->midiPort();
		Engine::projectJournal()->clearJournal();
		track->addJournalCheckPoint(); // no device
		port->subscribeReadablePort(InA, true);
		track->addJournalCheckPoint(); // A is a choice
		port->subscribeReadablePort(InA, false);
		track->autoAssignMidiDevice(true);

		Engine::projectJournal()->undo();
		QVERIFY(port->isAutomaticallyAssigned());
		QCOMPARE(port->chosenReadablePorts(), QStringList{InA});
		Engine::projectJournal()->undo();
		QVERIFY(port->isAutomaticallyAssigned());
		QVERIFY(port->chosenReadablePorts().isEmpty());
		QCOMPARE(m_midi->inputsOf(port), QStringList{InA});
		other->autoAssignMidiDevice(true);
		QVERIFY(m_midi->inputsOf(port).isEmpty());
	}

	void restoreWithTheSwitchOffKeepsTheAutomaticConnection_data()
	{
		QTest::addColumn<bool>("raw");
		QTest::newRow("device list") << false;
		QTest::newRow("raw driver") << true;
	}

	void restoreWithTheSwitchOffKeepsTheAutomaticConnection()
	{
		QFETCH(bool, raw);
		if (raw) { useRawDriver(); }
		auto* track = addTrack("T");
		auto* other = addTrack("U");
		auto* port = track->midiPort();
		QVERIFY(!port->isReadable());
		track->addJournalCheckPoint();
		setAutomaticDevice(InA);
		track->autoAssignMidiDevice(true);
		if (!raw) { port->subscribeReadablePort(InB, true); }

		Engine::projectJournal()->undo();
		QVERIFY(port->isAutomaticallyAssigned());
		QVERIFY(port->isReadable());
		QVERIFY(port->isInputEnabled());
		QVERIFY(port->chosenReadablePorts().isEmpty());
		if (!raw) { QCOMPARE(m_midi->inputsOf(port), QStringList{InA}); }
		QVERIFY(!Engine::projectJournal()->canUndo());

		other->autoAssignMidiDevice(true);
		QVERIFY(!port->isAutomaticallyAssigned());
		if (raw) { QVERIFY(!port->isReadable()); }
		else { QVERIFY(m_midi->inputsOf(port).isEmpty()); }
	}
};

QTEST_GUILESS_MAIN(MidiPortTest)
#include "MidiPortTest.moc"
