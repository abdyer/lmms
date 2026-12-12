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

#include <limits>

#include <QDomDocument>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "AudioEngine.h"
#include "ConfigManager.h"
#include "Engine.h"
#include "FakeMidiClient.h"
#include "InstrumentTrack.h"
#include "MidiController.h"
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

	static MidiEvent pedalEvent(bool down)
	{
		return MidiEvent(MidiControlChange, 0, MidiControllerSustain, down ? 127 : 0);
	}

	//! Makes the full set of device choices one undo step
	static void choose(MidiPort* port, const QStringList& inputs, const QStringList& outputs)
	{
		port->addJournalCheckPoint();
		for (const auto& device : port->readablePorts().keys())
		{
			port->chooseReadablePort(device, inputs.contains(device));
		}
		for (const auto& device : port->writablePorts().keys())
		{
			port->subscribeWritablePort(device, outputs.contains(device));
		}
	}

	static void undo() { Engine::projectJournal()->undo(); }
	static void redo() { Engine::projectJournal()->redo(); }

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

	//! Some devices, such as the first APC Key 25, ignore note-off messages.
	//! A note-on with velocity 0 has the same meaning, and all devices obey it.
	void noteOffGoesOutAsNoteOnWithVelocityZero()
	{
		auto* port = addTrack("Pad")->midiPort();
		port->subscribeWritablePort(OutA, true);
		port->setFixedOutputVelocity(3);
		port->setFixedOutputNote(5);

		port->processOutEvent(noteOn(36), TimePos{});
		port->processOutEvent(noteOff(36), TimePos{});

		const auto sent = m_midi->sent();
		QCOMPARE(sent.size(), std::size_t{2});
		QCOMPARE(sent[0].event.type(), MidiNoteOn);
		QCOMPARE(sent[0].event.velocity(), 3);
		QCOMPARE(sent[1].device, OutA);
		QCOMPARE(sent[1].event.type(), MidiNoteOn);
		QCOMPARE(sent[1].event.key(), 5);
		QCOMPARE(sent[1].event.velocity(), 0);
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

	void lostNoteOffsEndTheHeldNotes_data()
	{
		QTest::addColumn<QString>("cause");
		QTest::addColumn<bool>("pedal");
		for (const auto* cause : {"disconnect", "switch", "channel", "focus"})
		{
			QTest::addRow("%s", cause) << QString(cause) << false;
			QTest::addRow("%s with the pedal down", cause) << QString(cause) << true;
		}
	}

	void lostNoteOffsEndTheHeldNotes()
	{
		QFETCH(QString, cause);
		QFETCH(bool, pedal);
		if (cause == "focus") { setAutomaticDevice(InA); }
		auto* track = addTrack("T");
		auto* port = track->midiPort();
		if (cause != "focus") { port->subscribeReadablePort(InA, true); }
		auto notesOn = QSignalSpy(track, &InstrumentTrack::midiNoteOn);
		auto notesOff = QSignalSpy(track, &InstrumentTrack::midiNoteOff);

		if (pedal) { m_midi->receive(InA, pedalEvent(true)); }
		m_midi->receive(InA, noteOn(60));
		m_midi->receive(InA, noteOn(64));
		// With the pedal down, the pedal holds this note after its note-off
		m_midi->receive(InA, noteOff(64));
		QCOMPARE(notesOff.count(), pedal ? 0 : 1);
		QCOMPARE(track->isSustainPedalPressed(), pedal);

		if (cause == "disconnect") { port->subscribeReadablePort(InA, false); }
		else if (cause == "switch") { port->setReadable(false); }
		else if (cause == "channel") { port->setInputChannel(5); }
		else { addTrack("Other"); }
		QCOMPARE(notesOff.count(), 2);
		QVERIFY(!track->isSustainPedalPressed());

		// The same key plays again after the next connection
		port->setInputChannel(0);
		port->subscribeReadablePort(InA, true);
		m_midi->receive(InA, noteOn(60));
		QCOMPARE(notesOn.count(), 3);
		m_midi->receive(InA, noteOff(60));
		QCOMPARE(notesOff.count(), 3);
	}

	void focusOnTheSameTrackKeepsTheHeldNotes()
	{
		setAutomaticDevice(InA);
		auto* track = addTrack("T");
		auto notesOff = QSignalSpy(track, &InstrumentTrack::midiNoteOff);
		m_midi->receive(InA, noteOn(60));
		track->autoAssignMidiDevice(true);
		savedPort(track);
		QCOMPARE(notesOff.count(), 0);
		m_midi->receive(InA, noteOff(60));
		QCOMPARE(notesOff.count(), 1);
	}

	void disconnectKeepsTheNotesOfClips()
	{
		auto* track = addTrack("T");
		track->midiPort()->subscribeReadablePort(InA, true);
		auto* clipNote = NotePlayHandleManager::acquire(track, 0, std::numeric_limits<f_cnt_t>::max() / 2,
			Note(TimePos(), TimePos(), 40), nullptr, -1, NotePlayHandle::Origin::MidiClip);
		QVERIFY(Engine::audioEngine()->addPlayHandle(clipNote));
		m_midi->receive(InA, noteOn(60));
		track->midiPort()->subscribeReadablePort(InA, false);
		QVERIFY(!clipNote->isReleased());
		track->silenceAllNotes();
	}

	void disconnectKeepsTheValueOfAMidiController()
	{
		QDomDocument doc;
		auto settings = doc.createElement("Midicontroller");
		settings.setAttribute("inputchannel", 1);
		settings.setAttribute("inputcontroller", MidiControllerSustain);
		settings.setAttribute("readable", 1);
		settings.setAttribute("inports", InA);
		auto controller = MidiController(Engine::getSong());
		controller.loadSettings(settings);
		auto* track = addTrack("T");
		track->midiPort()->subscribeReadablePort(InA, true);
		auto changes = QSignalSpy(&controller, &Controller::valueChanged);
		m_midi->receive(InA, pedalEvent(true));
		QCOMPARE(changes.count(), 1);

		track->midiPort()->subscribeReadablePort(InA, false);
		controller.subscribeReadablePorts({{InA, false}});
		QCOMPARE(changes.count(), 1);
	}

	void restoreWithThePedalDownIsSafe()
	{
		auto* track = addTrack("T");
		track->midiPort()->setReadable(true);
		Engine::projectJournal()->clearJournal();
		track->addJournalCheckPoint();
		track->midiPort()->subscribeReadablePort(InA, true);
		m_midi->receive(InA, pedalEvent(true));
		for (int key = 40; key < 60; ++key)
		{
			m_midi->receive(InA, noteOn(key));
			m_midi->receive(InA, noteOff(key));
		}
		// The restore deletes the notes, and then disconnects the device and releases the pedal
		auto notesOff = QSignalSpy(track, &InstrumentTrack::midiNoteOff);
		Engine::projectJournal()->undo();
		QVERIFY(m_midi->inputsOf(track->midiPort()).isEmpty());
		QVERIFY(!track->isSustainPedalPressed());
		QCOMPARE(notesOff.count(), 0);
	}

	void deletionOfATrackWithHeldNotesIsSafe()
	{
		setAutomaticDevice(InA);
		auto* automatic = addTrack("T");
		m_midi->receive(InA, pedalEvent(true));
		m_midi->receive(InA, noteOn(60));
		delete automatic;
		setAutomaticDevice("none");
		auto* chosen = addTrack("U");
		chosen->midiPort()->subscribeReadablePort(InA, true);
		m_midi->receive(InA, noteOn(60));
		delete chosen;
	}

	void eachConnectionChangeUpdatesTheMenus()
	{
		auto* track = addTrack("T");
		auto* port = track->midiPort();
		port->setReadable(true);
		port->setWritable(true);
		auto inputs = QSignalSpy(port, &MidiPort::readablePortsChanged);
		auto outputs = QSignalSpy(port, &MidiPort::writablePortsChanged);
		port->subscribeReadablePort(InA, true);
		QCOMPARE(inputs.count(), 1);
		port->subscribeReadablePort(InA, true); // no change
		QCOMPARE(inputs.count(), 1);
		port->subscribeReadablePort(InA, false);
		QCOMPARE(inputs.count(), 2);
		QCOMPARE(outputs.count(), 0);
		port->subscribeWritablePort(OutA, true);
		port->subscribeWritablePort(OutA, true); // no change
		QCOMPARE(outputs.count(), 1);
		port->subscribeWritablePort(OutA, false);
		QCOMPARE(outputs.count(), 2);
		QCOMPARE(inputs.count(), 2);

		// A focus change
		setAutomaticDevice(InA);
		auto* other = addTrack("U");
		inputs.clear();
		track->autoAssignMidiDevice(true);
		QCOMPARE(inputs.count(), 1);
		other->autoAssignMidiDevice(true);
		QCOMPARE(inputs.count(), 2);
	}

	void signalComesAfterTheChange()
	{
		auto* port = addTrack("T")->midiPort();
		auto seen = QStringList{};
		auto context = QObject{}; // ends the connection, also after a failed check
		connect(port, &MidiPort::readablePortsChanged, &context, [&] { seen = port->readablePorts().keys(true); });
		port->subscribeReadablePort(InA, true);
		QCOMPARE(seen, QStringList{InA});
		port->subscribeReadablePort(InA, false);
		QVERIFY(seen.isEmpty());
	}

	void changeOfAChoiceMarksTheSongAsModified()
	{
		QTemporaryDir dir;
		const auto save = [&] {
			[&] { QVERIFY(Engine::getSong()->guiSaveProjectAs(dir.filePath("p.mmp"))); }();
			[&] { QVERIFY(!Engine::getSong()->isModified()); }();
		};
		auto* port = addTrack("T")->midiPort();
		port->setReadable(true);
		port->setWritable(true);

		save();
		port->subscribeReadablePort(InA, false); // no change
		port->subscribeWritablePort(OutA, false);
		QVERIFY(!Engine::getSong()->isModified());
		for (const bool subscribe : {true, false})
		{
			port->subscribeReadablePort(InA, subscribe);
			QVERIFY(Engine::getSong()->isModified());
			save();
			port->subscribeWritablePort(OutA, subscribe);
			QVERIFY(Engine::getSong()->isModified());
			save();
		}
	}

	void automaticAssignmentDoesNotMarkTheSongAsModified_data()
	{
		QTest::addColumn<bool>("raw");
		QTest::newRow("device list") << false;
		QTest::newRow("raw driver") << true;
	}

	void automaticAssignmentDoesNotMarkTheSongAsModified()
	{
		QFETCH(bool, raw);
		if (raw) { useRawDriver(); }
		QTemporaryDir dir;
		auto* track = addTrack("T");
		auto* other = addTrack("U");
		setAutomaticDevice(InA);
		QVERIFY(Engine::getSong()->guiSaveProjectAs(dir.filePath("p.mmp")));
		QVERIFY(!Engine::getSong()->isModified());

		track->autoAssignMidiDevice(true); // also turns on "Receive MIDI-events"
		QVERIFY(track->midiPort()->isReadable());
		other->autoAssignMidiDevice(true);
		QVERIFY(!Engine::getSong()->isModified());
		if (raw) { return; }

		// The saved state stays the same also when the menu removes the automatic device
		other->midiPort()->subscribeReadablePort(InA, false);
		QVERIFY(!Engine::getSong()->isModified());
		track->autoAssignMidiDevice(true);
		track->midiPort()->chooseReadablePort(InA, true);
		QVERIFY(Engine::getSong()->isModified());
	}

	void eachChangeIsOneUndoStep()
	{
		auto* track = addTrack("T");
		auto* port = track->midiPort();
		choose(port, {InA}, {OutA}); // also turns on the two switches
		choose(port, {InB}, {OutA});
		choose(port, {}, {});

		const auto check = [&](const QStringList& inputs, const QStringList& outputs) {
			QCOMPARE(m_midi->inputsOf(port), inputs);
			QCOMPARE(m_midi->outputsOf(port), outputs);
		};
		undo(); check({InB}, {OutA});
		undo(); check({InA}, {OutA});
		undo(); check({}, {});
		QVERIFY(!port->isReadable());
		QVERIFY(!port->isWritable());
		QVERIFY(!Engine::projectJournal()->canUndo());
		redo(); check({InA}, {OutA});
		QVERIFY(port->isReadable());
		QVERIFY(port->isWritable());
		redo(); check({InB}, {OutA});
		redo(); check({}, {});
		QVERIFY(!Engine::projectJournal()->canRedo());
	}

	void deviceStepsMixWithTrackSteps()
	{
		auto* track = addTrack("T");
		auto* port = track->midiPort();
		choose(port, {InA}, {});
		track->addJournalCheckPoint();
		track->createClip(TimePos(0));
		choose(port, {InA, InB}, {});

		undo();
		QCOMPARE(m_midi->inputsOf(port), QStringList{InA});
		QCOMPARE(track->numOfClips(), 1);
		undo();
		QCOMPARE(m_midi->inputsOf(port), QStringList{InA});
		QCOMPARE(track->numOfClips(), 0);
		undo();
		QVERIFY(m_midi->inputsOf(port).isEmpty());
		redo();
		redo();
		redo();
		QCOMPARE(m_midi->inputsOf(port), (QStringList{InA, InB}));
		QCOMPARE(track->numOfClips(), 1);
	}

	void undoStepDoesNotHaveTheAutomaticDevice()
	{
		setAutomaticDevice(InA);
		auto* track = addTrack("T"); // has A automatically
		auto* port = track->midiPort();
		choose(port, {InB}, {});
		addTrack("U")->setName("U"); // takes the automatic device
		port->addJournalCheckPoint();
		port->subscribeReadablePort(InB, false);
		undo();
		QCOMPARE(m_midi->inputsOf(port), QStringList{InB});

		// A step that the port takes while it has the automatic device
		track->autoAssignMidiDevice(true);
		Engine::projectJournal()->clearJournal();
		choose(port, {}, {});
		findTrack("U")->autoAssignMidiDevice(true);
		undo();
		QCOMPARE(m_midi->inputsOf(port), QStringList{InB});
	}

	void undoAndRedoEndTheHeldNotes()
	{
		auto* track = addTrack("T");
		auto* port = track->midiPort();
		choose(port, {InA}, {});
		auto notesOff = QSignalSpy(track, &InstrumentTrack::midiNoteOff);
		m_midi->receive(InA, noteOn(60));
		undo();
		QCOMPARE(notesOff.count(), 1);
		redo();
		choose(port, {}, {});
		undo();
		m_midi->receive(InA, noteOn(60));
		redo();
		QCOMPARE(notesOff.count(), 2);
	}

	void undoStepOfADeletedTrackIsSkipped()
	{
		auto* track = addTrack("T");
		choose(track->midiPort(), {InA}, {});
		delete track;
		undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void projectFileHasNoJournalData()
	{
		QTemporaryDir dir;
		addTrack("T")->midiPort()->subscribeReadablePort(InA, true);
		QVERIFY(Engine::getSong()->saveProjectFile(dir.filePath("p.mmp")));
		QFile file(dir.filePath("p.mmp"));
		QVERIFY(file.open(QIODevice::ReadOnly));
		QDomDocument doc;
		QVERIFY(doc.setContent(file.readAll()));
		const auto ports = doc.elementsByTagName("midiport");
		QVERIFY(!ports.isEmpty());
		for (int i = 0; i < ports.size(); ++i) { QVERIFY(!ports.at(i).hasChildNodes()); }
	}
};

QTEST_GUILESS_MAIN(MidiPortTest)
#include "MidiPortTest.moc"
