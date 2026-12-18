/*
 * ControlApiTest.cpp - contract tests for the control socket methods
 *
 * Copyright (c) 2026 Andy Dyer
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

#include <algorithm>

#include <QDir>
#include <QDomDocument>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTranslator>
#include <QtTest>

#include "AudioBuffer.h"
#include "AudioEngine.h"
#include "AutomatableModel.h"
#include "AutomationClip.h"
#include "AutomationTrack.h"
#include "ConfigManager.h"
#include "ControlApi.h"
#include "ControlKnobTable.h"
#include "Controller.h"
#include "ControllerConnection.h"
#include "LfoController.h"
#include "MacroController.h"
#include "MidiController.h"
#include "DataFile.h"
#include "DummyEffect.h"
#include "Effect.h"
#include "EffectChain.h"
#include "Engine.h"
#include "FakeMidiClient.h"
#include "Instrument.h"
#include "InstrumentTrack.h"
#include "lmmsconfig.h"
#include "MidiClip.h"
#include "MidiDummy.h"
#include "Mixer.h"
#include "Note.h"
#include "NotePlayHandle.h"
#include "PathUtil.h"
#include "PatternStore.h"
#include "PatternTrack.h"
#include "plugins/PeakControllerEffect/PeakControllerEffect.h"
#include "ProjectJournal.h"
#include "SampleClip.h"
#include "SampleTrack.h"
#include "Song.h"
#include "TempoSyncKnobModel.h"
#include "Timeline.h"

using namespace lmms;

class ControlApiTest : public QObject
{
	Q_OBJECT
private:
	ControlApi* m_api = nullptr;
	//! The fake MIDI client of the test that called useFakeMidi(), or nullptr
	FakeMidiClient* m_midi = nullptr;
	//! The home folder of the test. See initTestCase().
	QTemporaryDir m_home;

	//! Calls a method that must succeed and gives its result
	QJsonObject ok(const QString& method, const QJsonObject& params = {})
	{
		const auto reply = m_api->call(method, params);
		if (!reply.ok)
		{
			qWarning() << method << "failed:" << reply.error.code << reply.error.message << reply.error.data;
		}
		[&] { QVERIFY(reply.ok); }();
		return reply.result;
	}

	//! Calls a method that must fail and gives its error
	ControlError fail(const QString& method, const QJsonObject& params = {})
	{
		const auto reply = m_api->call(method, params);
		if (reply.ok) { qWarning() << method << "succeeded:" << reply.result; }
		[&] { QVERIFY(!reply.ok); }();
		return reply.error;
	}

	InstrumentTrack* addInstrumentTrack(const QString& name)
	{
		auto* track = dynamic_cast<InstrumentTrack*>(Track::create(Track::Type::Instrument, Engine::getSong()));
		track->loadInstrument("tripleoscillator");
		track->setName(name);
		return track;
	}

	//! True if TripleOscillator loaded into the track. On Windows a plugin imports
	//! its LMMS symbols from lmms.exe, so it may not load into a test executable.
	static bool hasTripleOscillator(const InstrumentTrack* track)
	{
		const auto* instrument = track->instrument();
		const auto loaded = instrument && instrument->descriptor()
			&& QString(instrument->descriptor()->name) == "tripleoscillator";
#ifndef LMMS_BUILD_WIN32
		[&] { QVERIFY2(loaded, "TripleOscillator did not load. Is LMMS_PLUGIN_DIR set?"); }();
#endif
		return loaded;
	}

	MidiClip* addMidiClip(Track* track, int start)
	{
		auto* clip = dynamic_cast<MidiClip*>(track->createClip(TimePos{start}));
		clip->movePosition(TimePos{start});
		return clip;
	}

	//! Gives an empty project with no file name. clearProject() keeps the file name.
	static void newProjectWithNoFile()
	{
		Engine::getSong()->createNewProject();
		Engine::getSong()->clearProject();
		[&] { QVERIFY(Engine::getSong()->projectFileName().isEmpty()); }();
	}

	static QJsonObject findByName(const QJsonArray& list, const QString& name)
	{
		for (const auto& item : list)
		{
			if (item.toObject()["name"].toString() == name) { return item.toObject(); }
		}
		return {};
	}

	//! Writes a short 16-bit mono WAV file and gives its path
	static QString writeWav(const QString& path, int frames = 441)
	{
		auto data = QByteArray{};
		const auto putU32 = [&data](quint32 v) {
			for (int i = 0; i < 4; ++i) { data.append(char((v >> (8 * i)) & 0xff)); }
		};
		const auto putU16 = [&data](quint16 v) { data.append(char(v & 0xff)); data.append(char(v >> 8)); };
		const auto bytes = static_cast<quint32>(frames * 2);
		data.append("RIFF");
		putU32(36 + bytes);
		data.append("WAVEfmt ");
		putU32(16);
		putU16(1); // PCM
		putU16(1); // mono
		putU32(44100);
		putU32(44100 * 2);
		putU16(2);
		putU16(16);
		data.append("data");
		putU32(bytes);
		for (int i = 0; i < frames; ++i) { putU16(static_cast<quint16>((i % 100) * 300)); }
		writeFile(path, data);
		return path;
	}

	static void writeFile(const QString& path, const QByteArray& content)
	{
		QDir().mkpath(QFileInfo(path).absolutePath());
		QFile file(path);
		[&] { QVERIFY(file.open(QIODevice::WriteOnly)); }();
		file.write(content);
	}

	//! The file that the instrument of a track stores in the project ("src")
	static QString storedFile(InstrumentTrack* track)
	{
		auto doc = QDomDocument{};
		auto root = doc.createElement("root");
		doc.appendChild(root);
		return track->instrument()->saveState(doc, root).attribute("src");
	}

	//! Adds an instrument track with a plugin through the API. Gives the track,
	//! or nullptr if the plugin did not load.
	InstrumentTrack* addPluginTrack(const QString& plugin)
	{
		const auto reply = m_api->call("add_instrument_track", {{"plugin", plugin}});
		if (!reply.ok) { return nullptr; }
		return dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().back());
	}

	//! A mono LADSPA effect of CMT with a delay time and a dry/wet knob
	static QString echoName() { return "ladspa:cmt/delay_1s"; }

	//! True if the built-in effects can load (see hasTripleOscillator)
	bool hasEffects()
	{
		const auto reply = m_api->call("add_effect", {{"target", "mixer/0"}, {"plugin", "amplifier"}});
		if (reply.ok) { ok("remove_effect", {{"effect", reply.result["handle"]}}); }
		Engine::projectJournal()->clearJournal();
#ifndef LMMS_BUILD_WIN32
		[&] { QVERIFY2(reply.ok, "Amplifier did not load. Is LMMS_PLUGIN_DIR set?"); }();
#endif
		return reply.ok;
	}

	//! True if the LADSPA effect of CMT can load
	bool hasEcho()
	{
#ifdef LMMS_TEST_CMT
		if (!hasEffects()) { return false; }
		const auto found = ok("find_effects", {{"query", echoName()}})["total"].toInt() == 1;
		[&] { QVERIFY2(found, "CMT is built, but its effects are not in the list"); }();
		return found;
#else
		return false;
#endif
	}

	//! Adds an effect through the API and gives its entry
	QJsonObject addEffect(const QString& target, const QString& plugin)
	{
		return ok("add_effect", {{"target", target}, {"plugin", plugin}});
	}

	//! The names of the effects of a chain, in chain order
	QStringList effectNames(const QString& target)
	{
		auto names = QStringList{};
		for (const auto& effect : ok("list_effects", {{"target", target}})["effects"].toArray())
		{
			names << effect.toObject()["name"].toString();
		}
		return names;
	}

	//! The knobs of a target and of its groups
	QJsonArray allKnobs(const QString& target)
	{
		const auto summary = ok("list_params", {{"target", target}});
		auto knobs = summary["knobs"].toArray();
		for (const auto& group : summary["groups"].toArray())
		{
			const auto below = ok("list_params", {{"target", group.toObject()["path"]}})["knobs"].toArray();
			for (const auto& knob : below) { knobs.append(knob); }
		}
		return knobs;
	}

	//! Makes a track "Bass" and a mixer channel "Drums". Gives their paths.
	QStringList chainTargets()
	{
		addInstrumentTrack("Bass");
		const auto index = Engine::mixer()->createChannel();
		Engine::mixer()->mixerChannel(index)->m_name = "Drums";
		Engine::projectJournal()->clearJournal();
		return {"tracks/\"Bass\"", "mixer/\"Drums\""};
	}

	static EffectChain* chainOf(const QString& target)
	{
		if (target.startsWith("mixer")) { return &Engine::mixer()->mixerChannel(1)->m_fxChain; }
		return dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front())->audioBusHandle()->effects();
	}

	//! Undoes every step and gives the number of steps
	int undoAll()
	{
		auto steps = 0;
		while (Engine::projectJournal()->canUndo()) { ok("undo"); ++steps; }
		return steps;
	}

	//! Puts an effect whose plugin does not exist into a chain, as a project load does
	static void addMissingEffect(EffectChain* chain)
	{
		auto doc = DataFile{DataFile::Type::JournalData};
		chain->saveState(doc, doc.content());
		auto state = doc.content().firstChildElement();
		state.setAttribute("numofeffects", state.attribute("numofeffects").toInt() + 1);
		auto effect = doc.createElement("effect");
		effect.setAttribute("name", "no_such_plugin");
		effect.setAttribute("secret", "keep me");
		auto key = doc.createElement("key");
		auto attribute = doc.createElement("attribute");
		attribute.setAttribute("name", "plugin");
		attribute.setAttribute("value", "gone");
		key.appendChild(attribute);
		effect.appendChild(key);
		state.appendChild(effect);
		const auto enabled = chain->enabledModel()->value();
		chain->restoreState(state);
		chain->enabledModel()->setValue(enabled);
		Engine::projectJournal()->clearJournal();
	}

	//! The saved XML of an object
	static QString savedXml(SerializingObject* object)
	{
		auto doc = QDomDocument{};
		auto root = doc.createElement("root");
		doc.appendChild(root);
		object->saveState(doc, root);
		return doc.toString();
	}

	//! True if a name is one that the socket gives to a knob with no name
	static bool isSocketName(const QString& name)
	{
		for (const auto& entry : controlKnobTable())
		{
			if (!entry.socketName) { continue; }
			const auto parts = QString(entry.socketName).split("%1");
			auto pattern = QStringList{};
			for (const auto& part : parts) { pattern << QRegularExpression::escape(part); }
			if (QRegularExpression("^" + pattern.join("\\d+") + "$").match(name).hasMatch()) { return true; }
		}
		return false;
	}

	//! Checks that each entry of the knob table finds at least one knob, and that
	//! each list of names has one name for each value. Loads each plugin of the table.
	void checkKnobTable()
	{
		auto plugins = QSet<QString>{};
		for (const auto& entry : controlKnobTable())
		{
			plugins.insert(entry.instrument ? entry.instrument : entry.plugin);
		}
		plugins.remove("*");
		plugins.remove("");
		// An LFO controller is not a plugin. Add one to the rack.
		plugins.remove("lfocontroller");
		plugins.insert("tripleoscillator");
		auto loaded = QSet<QString>{"", "*"};
		if (m_api->call("add_controller", {{"name", "LFO"}}).ok) { loaded.insert("lfocontroller"); }
		auto skipped = QStringList{};
		const auto bass = addInstrumentTrack("Bass");
		for (const auto& plugin : plugins)
		{
			if (m_api->call("add_instrument_track", {{"plugin", plugin}}).ok
				|| m_api->call("add_effect", {{"target", "tracks/\"Bass\""}, {"plugin", plugin}}).ok)
			{
				loaded.insert(plugin);
			}
			else { skipped << plugin; }
		}
		if (!skipped.isEmpty()) { qWarning() << "These plugins did not load, so their table entries are skipped:" << skipped; }
		if (!hasTripleOscillator(bass)) { QSKIP("TripleOscillator cannot load in this test executable"); }

		// All knobs of the tracks, their instruments and their effects
		auto models = std::vector<AutomatableModel*>{};
		for (auto* track : Engine::getSong()->tracks())
		{
			auto objects = std::vector<QObject*>{track};
			auto* instrumentTrack = dynamic_cast<InstrumentTrack*>(track);
			if (instrumentTrack->instrument()) { objects.push_back(instrumentTrack->instrument()); }
			for (auto* effect : instrumentTrack->audioBusHandle()->effects()->effects()) { objects.push_back(effect); }
			for (auto* object : objects)
			{
				for (auto* model : object->findChildren<AutomatableModel*>()) { models.push_back(model); }
			}
		}
		for (auto* controller : Engine::getSong()->controllers())
		{
			for (auto* model : controller->findChildren<AutomatableModel*>()) { models.push_back(model); }
		}

		auto found = QSet<const ControlKnobTableEntry*>{};
		for (auto* model : models)
		{
			const auto* entry = controlKnobTableEntry(model);
			if (!entry) { continue; }
			found.insert(entry);
			if (!entry->options.empty())
			{
				auto values = static_cast<int>(std::lround(model->maxValue<float>() - model->minValue<float>())) + 1;
				// LMMS gives the LFO waveform the range 0 to 8: 7 is "User-defined" and 8 is no
				// wave. The table names only 0 to 6, so the socket refuses 7 and 8.
				if (QString(entry->plugin) == "lfocontroller" && QString(entry->text) == "Oscillator waveform") { values -= 2; }
				QVERIFY2(values == static_cast<int>(entry->options.size()),
					qPrintable(QString("%1 has %2 values and %3 names").arg(model->fullDisplayName())
						.arg(values).arg(entry->options.size())));
			}
		}
		for (const auto& entry : controlKnobTable())
		{
			const auto* plugin = entry.instrument ? entry.instrument : entry.plugin;
			if (!loaded.contains(plugin)) { continue; }
			QVERIFY2(found.contains(&entry), qPrintable(QString("No knob for the entry %1 \"%2\" %3")
				.arg(plugin, entry.text, entry.socketName ? entry.socketName : "")));
		}
	}

	//! A Peak Controller effect and the controller that the song got for it
	struct Peak
	{
		Effect* effect = nullptr;
		Controller* controller = nullptr;
		QString handle;
	};

	//! Adds a Peak Controller effect to a chain through the API
	Peak addPeak(const QString& target)
	{
		const auto entry = addEffect(target, "peakcontrollereffect");
		const auto handle = entry["handle"].toString();
		auto* effect = dynamic_cast<Effect*>(
			Engine::projectJournal()->journallingObject(handle.section(':', 2).toUInt()));
		// A new Peak Controller effect adds its controller at the end of the list
		auto* controller = Engine::getSong()->controllers().back();
		[&] { QVERIFY(effect && controller->type() == Controller::ControllerType::Peak); }();
		return {effect, controller, handle};
	}

	//! A knob of an effect, by its display name
	static AutomatableModel* effectKnob(Effect* effect, const QString& name)
	{
		for (auto* knob : effect->findChildren<AutomatableModel*>())
		{
			if (knob->displayName() == name) { return knob; }
		}
		return nullptr;
	}

	//! Sends periods of a constant level through an effect, as the audio thread does
	static void feed(Effect* effect, float level, int periods = 1)
	{
		const auto frames = Engine::audioEngine()->framesPerPeriod();
		for (auto p = 0; p < periods; ++p)
		{
			auto buffer = AudioBuffer{frames};
			buffer.allocateInterleavedBuffer();
			auto interleaved = buffer.interleavedBuffer().asSampleFrames();
			for (auto f = std::size_t{0}; f < frames; ++f) { interleaved[f] = SampleFrame{level, level}; }
			auto planar = buffer.groupBuffers(0);
			for (auto c = 0; c < 2; ++c)
			{
				for (auto f = std::size_t{0}; f < frames; ++f) { planar.buffer(c)[f] = level; }
				buffer.assumeNonSilent(c);
			}
			effect->processAudioBuffer(buffer);
			Controller::triggerFrameCounter();
		}
	}

	//! The value of a knob after some periods with no new input to the controllers
	static float settledValue(AutomatableModel* knob)
	{
		auto value = 0.f;
		for (auto p = 0; p < 4; ++p)
		{
			Controller::triggerFrameCounter();
			value = knob->value<float>();
		}
		return value;
	}

	//! Puts in a MIDI driver with a device list. Call it before you make the tracks.
	FakeMidiClient* useFakeMidi()
	{
		m_midi = new FakeMidiClient({"APC Key 25:APC Key 25", "IAC Driver:Bus 1", "Synth, Port 1"},
			{"APC Key 25:APC Key 25", "IAC Driver:Bus 1"});
		Engine::audioEngine()->setMidiClient(m_midi, "Fake MIDI");
		return m_midi;
	}

	static void setAutomaticDevice(const QString& device)
	{
		ConfigManager::inst()->setValue("midi", "midiautoassign", device);
	}

	//! Adds a track with TripleOscillator through the API and gives its path
	QString addMidiTrack(const QString& name)
	{
		auto* track = addInstrumentTrack(name);
		Engine::projectJournal()->clearJournal();
		return QString("tracks/%1").arg(trackIndex(track));
	}

	static int trackIndex(const Track* track)
	{
		const auto& tracks = Engine::getSong()->tracks();
		return static_cast<int>(std::find(tracks.begin(), tracks.end(), track) - tracks.begin());
	}

	//! The "midi" part of the list_tracks entry of a track
	QJsonObject midiOf(const QString& track)
	{
		return ok("list_tracks")["tracks"].toArray()[track.section('/', 1).toInt()].toObject()["midi"].toObject();
	}

	static QStringList strings(const QJsonValue& value)
	{
		auto list = QStringList{};
		for (const auto& item : value.toArray()) { list << item.toString(); }
		return list;
	}

	static QStringList inputNames(const QJsonObject& list)
	{
		auto names = QStringList{};
		for (const auto& item : list["inputs"].toArray()) { names << item.toObject()["name"].toString(); }
		return names;
	}

	//! Calls set_midi_devices, which must fail, and checks that the call changed nothing
	ControlError failMidiDevices(const QString& track, const QJsonObject& lists)
	{
		auto params = lists;
		params["track"] = track;
		const auto before = midiOf(track);
		const auto error = fail("set_midi_devices", params);
		[&] { QCOMPARE(midiOf(track), before); }();
		[&] { QVERIFY(!Engine::projectJournal()->canUndo()); }();
		return error;
	}

	//! Saves the project and gives the "inports" and "outports" of each track by name, from the file
	QMap<QString, QStringList> savedDevices(const QString& file)
	{
		ok("save_project", {{"path", file}, {"overwrite", true}});
		auto doc = QDomDocument{};
		QFile in(file);
		[&] { QVERIFY(in.open(QIODevice::ReadOnly)); }();
		[&] { QVERIFY(bool(doc.setContent(&in))); }();
		auto devices = QMap<QString, QStringList>{};
		const auto tracks = doc.elementsByTagName("track");
		for (auto i = 0; i < tracks.size(); ++i)
		{
			const auto track = tracks.at(i).toElement();
			const auto port = track.elementsByTagName("midiport").at(0).toElement();
			devices[track.attribute("name")] = QStringList{port.attribute("inports"), port.attribute("outports")};
		}
		return devices;
	}

	//! Links a knob to a controller as the GUI does
	static void linkInLmms(AutomatableModel* knob, Controller* controller)
	{
		knob->setControllerConnection(new ControllerConnection(controller));
	}

	//! The knob of the rack LFO "Wobble" with this name. Adds the LFO first if it is not there.
	AutomatableModel* wobbleKnob(const QString& name)
	{
		if (!m_api->call("list_controllers", {}).result["controllers"].toArray().size())
		{
			ok("add_controller", {{"name", "Wobble"}});
		}
		auto* lfo = dynamic_cast<LfoController*>(Engine::getSong()->controllers().back());
		for (auto* knob : lfo->findChildren<AutomatableModel*>(QString{}, Qt::FindDirectChildrenOnly))
		{
			if (knob->displayName() == name) { return knob; }
		}
		return nullptr;
	}

	QJsonObject listedKnob(const QString& path)
	{
		return ok("list_params", {{"target", path}})["knobs"].toArray()[0].toObject();
	}

	static constexpr auto WobbleSpeed = "controllers/\"Wobble\"/knobs/\"Oscillator speed\"";
	static constexpr auto WobbleMultiplier = "controllers/\"Wobble\"/knobs/\"Frequency Multiplier\"";

private slots:
	void initTestCase()
	{
		// Give LMMS a home folder of its own, before the first use of ConfigManager.
		// The working folder of the user can be in ~/Documents, where macOS stops a
		// new binary with a privacy prompt in the plugin search. LMMS uses
		// "~/lmms/" as the working folder if "~/lmms/projects/" exists. Also,
		// ConfigManager writes "~/.lmmsrc.xml" when Engine::destroy() deletes it.
		QVERIFY(m_home.isValid());
		// On Windows, Qt does not read HOME and LMMS does not use the Documents folder
		// in the same way, so the tests use the normal folders there.
#ifndef Q_OS_WIN
		QVERIFY(QDir(m_home.path()).mkpath("lmms/projects"));
		qputenv("HOME", m_home.path().toLocal8Bit());
#endif

		// Turn MIDI auto-assign off, so that the settings of the user do not change the tests
		ConfigManager::inst()->setValue("midi", "midiautoassign", "none");
#ifndef Q_OS_WIN
		QVERIFY2(ConfigManager::inst()->workingDir().startsWith(QDir(m_home.path()).canonicalPath())
			|| ConfigManager::inst()->workingDir().startsWith(m_home.path()),
			qPrintable("The working folder is not in the test home: " + ConfigManager::inst()->workingDir()));
#endif
		// The note handles must exist before a live MIDI note arrives, as in main.cpp
		NotePlayHandleManager::init();
		Engine::init(true);
		m_api = new ControlApi;
	}

	void cleanupTestCase()
	{
		// If initTestCase() stopped before Engine::init(), there is no engine to destroy
		if (!m_api) { return; }
		delete m_api;
		Engine::destroy();
	}

	void init()
	{
		Engine::getSong()->clearProject();
		m_api->setSessionHooks({});
	}

	void cleanup()
	{
		if (!m_midi) { return; }
		// Delete the tracks first, so that no port has the fake client
		Engine::getSong()->clearProject();
		setAutomaticDevice("none");
		Engine::audioEngine()->setMidiClient(new MidiDummy, MidiDummy::name());
		m_midi = nullptr;
	}

	void methodsListTheReadMethods()
	{
		const auto methods = ControlApi::methods();
		for (const auto* name : {"get_project_summary", "list_tracks", "list_clips", "get_notes",
			"list_plugins", "list_params"})
		{
			QVERIFY2(methods.contains(name), name);
		}
	}

	void unknownMethod()
	{
		QCOMPARE(fail("no_such_method").code, int{ControlError::MethodNotFound});
	}

	void unknownParam()
	{
		const auto error = fail("list_plugins", {{"type", "instrument"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["param"].toString(), QString("type"));
	}

	void missingParam()
	{
		const auto error = fail("list_clips");
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["param"].toString(), QString("track"));
	}

	void wrongParamType()
	{
		const auto error = fail("list_clips", {{"track", 3}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["param"].toString(), QString("track"));
	}

	void summaryOfEmptyProject()
	{
		const auto summary = ok("get_project_summary");
		QCOMPARE(summary["gen"].toString(), m_api->gen());
		QVERIFY(summary["file"].isNull());
		QCOMPARE(summary["tempo"].toInt(), Engine::getSong()->getTempo());
		QCOMPARE(summary["ticks_per_bar"].toInt(), 192);
		QCOMPARE(summary["beats_per_bar"].toDouble(), 4.0);
		QCOMPARE(summary["time_signature"].toObject()["numerator"].toInt(), 4);
		QCOMPARE(summary["transport"].toObject()["state"].toString(), QString("stopped"));
		QCOMPARE(summary["transport"].toObject()["position"].toInt(), 0);
		QVERIFY(summary["loop"].toObject().contains("enabled"));
		QCOMPARE(summary["tracks"].toArray().size(), 0);
	}

	void summaryInSevenEight()
	{
		Engine::getSong()->getTimeSigModel().setNumerator(7);
		Engine::getSong()->getTimeSigModel().setDenominator(8);
		const auto summary = ok("get_project_summary");
		QCOMPARE(summary["ticks_per_bar"].toInt(), 168);
		QCOMPARE(summary["beats_per_bar"].toDouble(), 3.5);
	}

	void summaryListsTracks()
	{
		addInstrumentTrack("Bass");
		const auto tracks = ok("get_project_summary")["tracks"].toArray();
		QCOMPARE(tracks.size(), 1);
		const auto track = tracks[0].toObject();
		QCOMPARE(track["name"].toString(), QString("Bass"));
		QCOMPARE(track["type"].toString(), QString("instrument"));
		QCOMPARE(track["path"].toString(), QString("tracks/\"Bass\""));
		QVERIFY(track["handle"].toString().startsWith(m_api->gen() + ":track:"));
	}

	void listTracksGivesInstrumentDetails()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		Track::create(Track::Type::Sample, Engine::getSong())->setName("Drums");
		const auto tracks = ok("list_tracks")["tracks"].toArray();
		QCOMPARE(tracks.size(), 2);

		const auto bass = tracks[0].toObject();
		QCOMPARE(bass["index"].toInt(), 0);
		QCOMPARE(bass["muted"].toBool(), false);
		QCOMPARE(bass["solo"].toBool(), false);
		QCOMPARE(bass["clip_count"].toInt(), 0);
		QCOMPARE(bass["instrument"].toObject()["name"].toString(), QString("tripleoscillator"));
		QCOMPARE(bass["instrument"].toObject()["display_name"].toString(), QString("TripleOscillator"));
		QCOMPARE(bass["volume"].toDouble(), 100.0);
		QCOMPARE(bass["pan"].toDouble(), 0.0);
		QVERIFY(bass.contains("mixer_channel"));

		const auto drums = tracks[1].toObject();
		QCOMPARE(drums["type"].toString(), QString("sample"));
		QCOMPARE(drums["path"].toString(), QString("tracks/\"Drums\""));
		QVERIFY(!drums.contains("instrument"));
		QCOMPARE(drums["volume"].toDouble(), 100.0);
		QCOMPARE(drums["pan"].toDouble(), 0.0);
		QVERIFY(drums.contains("mixer_channel"));
	}

	void listTracksByPathIndexAndHandle()
	{
		addInstrumentTrack("Bass");
		addInstrumentTrack("Lead \"A\"\\B");
		const auto all = ok("list_tracks")["tracks"].toArray();
		const auto lead = all[1].toObject();
		QCOMPARE(lead["path"].toString(), QString("tracks/\"Lead \\\"A\\\"\\\\B\""));

		for (const auto& address : {lead["path"].toString(), lead["handle"].toString(), QString("tracks/1")})
		{
			const auto one = ok("list_tracks", {{"track", address}})["tracks"].toArray();
			QCOMPARE(one.size(), 1);
			QCOMPARE(one[0].toObject()["handle"], lead["handle"]);
		}
	}

	void duplicateNamesUseIndexPathsAndAreAmbiguous()
	{
		addInstrumentTrack("Dup");
		addInstrumentTrack("Dup");
		const auto tracks = ok("list_tracks")["tracks"].toArray();
		QCOMPARE(tracks[0].toObject()["path"].toString(), QString("tracks/0"));
		QCOMPARE(tracks[1].toObject()["path"].toString(), QString("tracks/1"));

		const auto error = fail("list_tracks", {{"track", "tracks/\"Dup\""}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("ambiguous_path"));
		const auto matches = error.data["matches"].toArray();
		QCOMPARE(matches.size(), 2);
		QCOMPARE(matches[1].toObject()["index"].toInt(), 1);
		QCOMPARE(matches[1].toObject()["handle"], tracks[1].toObject()["handle"]);
	}

	void pathNotFoundListsNames()
	{
		addInstrumentTrack("Bass");
		for (const auto* path : {"tracks/\"Nope\"", "tracks/5"})
		{
			const auto error = fail("list_tracks", {{"track", path}});
			QCOMPARE(error.code, int{ControlError::NotFound});
			QCOMPARE(error.data["reason"].toString(), QString("path_not_found"));
			QCOMPARE(error.data["names"].toArray(), QJsonArray{"Bass"});
		}
	}

	void badAddresses()
	{
		addInstrumentTrack("Bass");
		for (const auto* address : {"tracks/Bass", "tracks/\"Bass", "tracks/0/notes/1", "nonsense",
			"1:track", "x:planet:1", "tracks/\"Bass\"/clips/\"a\"", "tracks/\"Bass\"/knobs/Volume"})
		{
			const auto error = fail("list_params", {{"target", address}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["reason"].toString(), QString("bad_address"));
		}
	}

	void handleIsStaleAfterProjectIsCleared()
	{
		addInstrumentTrack("Bass");
		const auto handle = ok("list_tracks")["tracks"].toArray()[0].toObject()["handle"].toString();
		const auto oldGen = m_api->gen();
		Engine::getSong()->clearProject();
		QVERIFY(m_api->gen() != oldGen);

		addInstrumentTrack("Bass");
		const auto error = fail("list_tracks", {{"track", handle}});
		QCOMPARE(error.code, int{ControlError::NotFound});
		QCOMPARE(error.data["reason"].toString(), QString("project_replaced"));
		QCOMPARE(error.data["handle"].toString(), handle);
	}

	void handleOfDeletedTrackIsNotFound()
	{
		auto* track = addInstrumentTrack("Bass");
		const auto handle = ok("list_tracks")["tracks"].toArray()[0].toObject()["handle"].toString();
		delete track;
		const auto error = fail("list_tracks", {{"track", handle}});
		QCOMPARE(error.code, int{ControlError::NotFound});
		QCOMPARE(error.data["reason"].toString(), QString("not_found"));
	}

	void handleWithWrongKind()
	{
		auto* track = addInstrumentTrack("Bass");
		const auto handle = QString("%1:clip:%2").arg(m_api->gen()).arg(track->id());
		const auto error = fail("get_notes", {{"clip", handle}});
		QCOMPARE(error.code, int{ControlError::NotFound});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_kind"));
	}

	void clipAddressForTrackParam()
	{
		auto* track = addInstrumentTrack("Bass");
		addMidiClip(track, 0);
		const auto error = fail("list_clips", {{"track", "tracks/\"Bass\"/clips/0"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_object"));
	}

	void listClipsInTimelineOrder()
	{
		auto* track = addInstrumentTrack("Bass");
		auto* late = addMidiClip(track, 384);
		auto* early = addMidiClip(track, 0);
		early->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);

		const auto result = ok("list_clips", {{"track", "tracks/\"Bass\""}});
		QCOMPARE(result["track"].toObject()["path"].toString(), QString("tracks/\"Bass\""));
		const auto clips = result["clips"].toArray();
		QCOMPARE(clips.size(), 2);

		const auto first = clips[0].toObject();
		QCOMPARE(first["index"].toInt(), 0);
		QCOMPARE(first["path"].toString(), QString("tracks/\"Bass\"/clips/0"));
		QCOMPARE(first["handle"].toString(), QString("%1:clip:%2").arg(m_api->gen()).arg(early->id()));
		QCOMPARE(first["kind"].toString(), QString("midi"));
		QCOMPARE(first["start"].toInt(), 0);
		QCOMPARE(first["muted"].toBool(), false);
		QCOMPARE(first["note_count"].toInt(), 1);
		QVERIFY(first.contains("length"));
		QVERIFY(first.contains("name"));

		QCOMPARE(clips[1].toObject()["start"].toInt(), 384);
		QCOMPARE(clips[1].toObject()["handle"].toString(), QString("%1:clip:%2").arg(m_api->gen()).arg(late->id()));
	}

	void listClipsOfEmptyTrack()
	{
		addInstrumentTrack("Bass");
		QCOMPARE(ok("list_clips", {{"track", "tracks/0"}})["clips"].toArray().size(), 0);
	}

	void getNotesSortedByStartThenKey()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 192);
		clip->addNote(Note{TimePos{24}, TimePos{96}, 64, 80, -20}, false);
		clip->addNote(Note{TimePos{48}, TimePos{0}, 67}, false);
		clip->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);

		const auto result = ok("get_notes", {{"clip", "tracks/\"Bass\"/clips/0"}});
		const auto clipRef = result["clip"].toObject();
		QCOMPARE(clipRef["start"].toInt(), 192);
		QVERIFY(clipRef.contains("length"));
		QVERIFY(clipRef.contains("handle"));

		const auto notes = result["notes"].toArray();
		QCOMPARE(notes.size(), 3);
		QCOMPARE(notes[0].toObject()["key"].toInt(), 60);
		QCOMPARE(notes[1].toObject()["key"].toInt(), 67);
		const auto last = notes[2].toObject();
		QCOMPARE(last["start"].toInt(), 96);
		QCOMPARE(last["length"].toInt(), 24);
		QCOMPARE(last["key"].toInt(), 64);
		QCOMPARE(last["volume"].toInt(), 80);
		QCOMPARE(last["pan"].toInt(), -20);
		QVERIFY(!last.contains("step"));
	}

	void getNotesMarksStepNotes()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 0);
		auto note = Note{TimePos{12}, TimePos{0}, 60};
		note.setType(Note::Type::Step);
		clip->addNote(note, false);
		const auto notes = ok("get_notes", {{"clip", "tracks/\"Bass\"/clips/0"}})["notes"].toArray();
		QCOMPARE(notes[0].toObject()["step"].toBool(), true);
	}

	void getNotesOfSampleClip()
	{
		auto* track = Track::create(Track::Type::Sample, Engine::getSong());
		track->setName("Drums");
		track->createClip(TimePos{0});
		const auto error = fail("get_notes", {{"clip", "tracks/\"Drums\"/clips/0"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_clip_kind"));
		QCOMPARE(error.data["param"].toString(), QString("clip"));
	}

	void listParamsSummary()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		addMidiClip(track, 0);
		const auto result = ok("list_params", {{"target", "tracks/\"Bass\""}});
		QCOMPARE(result["target"].toObject()["path"].toString(), QString("tracks/\"Bass\""));

		const auto knobs = result["knobs"].toArray();
		const auto volume = findByName(knobs, "Volume");
		QCOMPARE(volume["path"].toString(), QString("tracks/\"Bass\"/knobs/\"Volume\""));
		QVERIFY(volume["handle"].toString().startsWith(m_api->gen() + ":knob:"));
		QCOMPARE(volume["type"].toString(), QString("float"));
		QCOMPARE(volume["value"].toDouble(), 100.0);
		QCOMPARE(volume["default"].toDouble(), 100.0);
		QCOMPARE(volume["min"].toDouble(), 0.0);
		QCOMPARE(volume["max"].toDouble(), 200.0);
		QVERIFY(volume.contains("step"));
		QVERIFY(volume.contains("display"));
		QCOMPARE(volume["automated"].toBool(), false);
		QCOMPARE(volume["controlled"].toBool(), false);
		QVERIFY(volume.contains("log_scale"));

		// The clip has a "Mute" model too, but clips are not knobs
		auto mutes = 0;
		for (const auto& knob : knobs) { mutes += knob.toObject()["name"] == "Mute" ? 1 : 0; }
		QCOMPARE(mutes, 1);
		QCOMPARE(findByName(knobs, "Mute")["type"].toString(), QString("bool"));

		const auto groups = result["groups"].toArray();
		const auto osc = findByName(groups, "TripleOscillator");
		QCOMPARE(osc["path"].toString(), QString("tracks/\"Bass\"/knobs/\"TripleOscillator\""));
		QVERIFY(osc["count"].toInt() > 10);
		QVERIFY(!osc.contains("handle"));
	}

	void listParamsSubPath()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto result = ok("list_params", {{"target", "tracks/\"Bass\"/knobs/\"TripleOscillator\""}});
		QVERIFY(!result.contains("groups"));
		const auto knobs = result["knobs"].toArray();
		QVERIFY(knobs.size() > 10);
		for (const auto& knob : knobs)
		{
			QVERIFY(knob.toObject()["path"].toString().startsWith("tracks/\"Bass\"/knobs/\"TripleOscillator\"/"));
		}
		const auto osc1 = findByName(knobs, "Osc 1 volume");
		QCOMPARE(osc1["path"].toString(), QString("tracks/\"Bass\"/knobs/\"TripleOscillator\"/\"Osc 1 volume\""));
		QCOMPARE(osc1["type"].toString(), QString("float"));

		// A combo knob gives its options, and its value is the index
		const auto arpeggio = ok("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Arpeggio\""}})["knobs"].toArray();
		const auto direction = findByName(arpeggio, "Arpeggio direction");
		QCOMPARE(direction["type"].toString(), QString("combo"));
		QCOMPARE(direction["options"].toArray()[0].toString(), QString("Up"));
		QCOMPARE(direction["options"].toArray().size(), direction["max"].toInt() + 1);
		QCOMPARE(direction["value"].toInt(), 0);

		// The full path of one knob lists that knob
		const auto one = ok("list_params", {{"target", osc1["path"]}})["knobs"].toArray();
		QCOMPARE(one.size(), 1);
		QCOMPARE(one[0].toObject()["handle"], osc1["handle"]);

		// A knob handle lists that knob
		const auto byHandle = ok("list_params", {{"target", osc1["handle"]}})["knobs"].toArray();
		QCOMPARE(byHandle.size(), 1);
		QCOMPARE(byHandle[0].toObject()["path"], osc1["path"]);
	}

	void listParamsOfTrackWithDefaultName()
	{
		// A new track has the name of its plugin. The MIDI port group must not
		// take the track name, because then two groups have the same path.
		auto* track = addInstrumentTrack("TripleOscillator");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto groups = ok("list_params", {{"target", "tracks/\"TripleOscillator\""}})["groups"].toArray();
		auto oscGroups = 0;
		for (const auto& group : groups) { oscGroups += group.toObject()["name"] == "TripleOscillator" ? 1 : 0; }
		QCOMPARE(oscGroups, 1);

		const auto osc = ok("list_params", {{"target", "tracks/\"TripleOscillator\"/knobs/\"TripleOscillator\""}});
		QVERIFY(!findByName(osc["knobs"].toArray(), "Osc 1 volume").isEmpty());

		const auto midi = ok("list_params", {{"target", "tracks/\"TripleOscillator\"/knobs/\"MIDI\""}});
		QVERIFY(!findByName(midi["knobs"].toArray(), "Input channel").isEmpty());

		// The MIDI path stays the same when the track is renamed
		track->setName("Lead");
		ok("list_params", {{"target", "tracks/\"Lead\"/knobs/\"MIDI\"/\"Input channel\""}});
	}

	void listParamsSubPathNotFound()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto error = fail("list_params", {{"target", "tracks/\"Bass\"/knobs/\"TripleOscillator\"/\"Nope\""}});
		QCOMPARE(error.code, int{ControlError::NotFound});
		QCOMPARE(error.data["reason"].toString(), QString("path_not_found"));
		QCOMPARE(error.data["segment"].toString(), QString("\"Nope\""));
		QVERIFY(error.data["names"].toArray().contains("Osc 1 volume"));
	}

	void listParamsSegmentWithSlash()
	{
		addInstrumentTrack("Bass");
		const auto knobs = ok("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Envelopes/LFOs\""}})["knobs"].toArray();
		QVERIFY(knobs.size() > 3);
		QVERIFY(knobs[0].toObject()["path"].toString().startsWith("tracks/\"Bass\"/knobs/\"Envelopes/LFOs\"/"));
	}

	void knobSiblingsWithSameNameAreAmbiguous()
	{
		auto* track = addInstrumentTrack("Bass");
		auto* twin = new FloatModel(0.f, 0.f, 1.f, 0.1f, track, "Volume");
		const auto error = fail("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Volume\""}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("ambiguous_path"));
		const auto matches = error.data["matches"].toArray();
		QCOMPARE(matches.size(), 2);
		QCOMPARE(matches[0].toObject()["path"].toString(), QString("tracks/\"Bass\"/knobs/\"Volume\"#0"));
		QCOMPARE(matches[1].toObject()["path"].toString(), QString("tracks/\"Bass\"/knobs/\"Volume\"#1"));
		const auto twinHandle = QString("%1:knob:%2").arg(m_api->gen()).arg(twin->id());
		QCOMPARE(matches[1].toObject()["handle"].toString(), twinHandle);

		// The path with the suffix selects one knob, and list_params gives that path
		const auto knob = ok("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Volume\"#1"}})["knobs"].toArray()[0].toObject();
		QCOMPARE(knob["handle"].toString(), twinHandle);
		QCOMPARE(knob["path"].toString(), QString("tracks/\"Bass\"/knobs/\"Volume\"#1"));
		const auto summary = ok("list_params", {{"target", "tracks/\"Bass\""}})["knobs"].toArray();
		auto paths = QStringList{};
		for (const auto& entry : summary) { paths << entry.toObject()["path"].toString(); }
		QVERIFY(paths.contains("tracks/\"Bass\"/knobs/\"Volume\"#0"));
		QVERIFY(!paths.contains("tracks/\"Bass\"/knobs/\"Volume\""));
	}

	void cutoffGroupAndKnobHaveSuffixes()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto envelopes = QString("tracks/\"Bass\"/knobs/\"Envelopes/LFOs\"");

		// #0 is the envelope group of the filter cutoff
		const auto group = ok("list_params", {{"target", envelopes + "/\"Cutoff frequency\"#0"}});
		QCOMPARE(group["target"].toObject()["path"].toString(), envelopes + "/\"Cutoff frequency\"#0");
		const auto groupKnobs = group["knobs"].toArray();
		QVERIFY(groupKnobs.size() > 3);
		for (const auto& entry : groupKnobs)
		{
			QVERIFY(entry.toObject()["path"].toString().startsWith(envelopes + "/\"Cutoff frequency\"#0/"));
		}

		// #1 is the filter cutoff knob
		const auto knob = ok("set_param", {{"knob", envelopes + "/\"Cutoff frequency\"#1"}, {"value", 2000}});
		QCOMPARE(knob["path"].toString(), envelopes + "/\"Cutoff frequency\"#1");
		QCOMPARE(knob["value"].toDouble(), 2000.0);

		// set_param on the group is still wrong_object
		const auto onGroup = fail("set_param", {{"knob", envelopes + "/\"Cutoff frequency\"#0"}, {"value", 1}});
		QCOMPARE(onGroup.data["reason"].toString(), QString("wrong_object"));

		// The bare name is ambiguous, and the error gives both paths
		const auto error = fail("set_param", {{"knob", envelopes + "/\"Cutoff frequency\""}, {"value", 2000}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("ambiguous_path"));
		const auto matches = error.data["matches"].toArray();
		QCOMPARE(matches.size(), 2);
		QCOMPARE(matches[0].toObject()["path"].toString(), envelopes + "/\"Cutoff frequency\"#0");
		QVERIFY(!matches[0].toObject().contains("handle"));
		QCOMPARE(matches[1].toObject()["path"].toString(), envelopes + "/\"Cutoff frequency\"#1");
		QCOMPARE(matches[1].toObject()["handle"], knob["handle"]);
		QVERIFY(error.message.contains("#<n>"));
	}

	void badOccurrenceSuffix()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto envelopes = QString("tracks/\"Bass\"/knobs/\"Envelopes/LFOs\"");
		const auto error = fail("list_params", {{"target", envelopes + "/\"Cutoff frequency\"#2"}});
		QCOMPARE(error.code, int{ControlError::NotFound});
		QCOMPARE(error.data["reason"].toString(), QString("path_not_found"));
		QCOMPARE(error.data["segment"].toString(), QString("\"Cutoff frequency\"#2"));

		const auto unique = fail("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Volume\"#1"}});
		QCOMPARE(unique.data["reason"].toString(), QString("path_not_found"));

		// The suffix is only for knob names, and needs digits
		for (const auto* address : {"tracks/\"Bass\"#0", "tracks/\"Bass\"/knobs/\"Volume\"#",
			"tracks/\"Bass\"/knobs/\"Volume\"#x", "tracks/\"Bass\"/knobs/\"Volume\"#-1",
			"tracks/\"Bass\"/knobs/\"Volume\"#1234567890"})
		{
			const auto bad = fail("list_params", {{"target", address}});
			QCOMPARE(bad.data["reason"].toString(), QString("bad_address"));
		}
	}

	void everyKnobPathIsUniqueAndResolves()
	{
		// One track for each instrument plugin, and one of each other track kind
		auto skipped = QStringList{};
		auto loaded = QStringList{};
		for (const auto& plugin : ok("list_plugins")["plugins"].toArray())
		{
			const auto name = plugin.toObject()["name"].toString();
#ifdef LMMS_TEST_DUMMY_CARLA
			// With no system Carla, the Carla plugins link to the dummy Carla library.
			// Its descriptors are null, so the constructor crashes. A real LMMS does
			// not load these plugins then: the AppImage excludes them.
			if (name.startsWith("carla")) { skipped << name; continue; }
#endif
			const auto reply = m_api->call("add_instrument_track", {{"plugin", name}});
			if (reply.ok) { loaded << name; } else { skipped << name; }
		}
		if (!skipped.isEmpty()) { qWarning() << "These plugins did not load and are skipped:" << skipped; }
		Track::create(Track::Type::Sample, Engine::getSong());
		Track::create(Track::Type::Pattern, Engine::getSong());
		Track::create(Track::Type::Automation, Engine::getSong());

		auto total = 0;
		auto switches = QStringList{};
		for (const auto& entry : ok("list_tracks")["tracks"].toArray())
		{
			const auto trackPath = entry.toObject()["path"].toString();
			const auto summary = ok("list_params", {{"target", trackPath}});
			auto knobs = summary["knobs"].toArray();
			for (const auto& group : summary["groups"].toArray())
			{
				for (const auto& knob : ok("list_params", {{"target", group.toObject()["path"]}})["knobs"].toArray())
				{
					knobs.append(knob);
				}
			}

			auto seen = QSet<QString>{};
			for (const auto& item : knobs)
			{
				const auto knob = item.toObject();
				const auto path = knob["path"].toString();
				QVERIFY2(!knob["name"].toString().isEmpty(), qPrintable("Knob with no name: " + path));
				// No sibling has the name that the socket gives to a knob with no name
				if (isSocketName(knob["name"].toString()))
				{
					QVERIFY2(!path.contains(QRegularExpression("#\\d+$")), qPrintable("Socket name repeats: " + path));
				}
				QVERIFY2(!seen.contains(path), qPrintable("Path listed twice: " + path));
				seen.insert(path);

				const auto reply = m_api->call("list_params", {{"target", path}});
				QVERIFY2(reply.ok, qPrintable(path + ": " + reply.error.message));
				const auto resolved = reply.result["knobs"].toArray()[0].toObject();
				QVERIFY2(resolved["handle"] == knob["handle"], qPrintable("Path resolves to another knob: " + path));
				QCOMPARE(resolved["path"].toString(), path);
				const auto name = knob["name"].toString();
				if (name.contains("wavetable enabled") || name == "Arpeggio enabled") { switches << name; }
			}
			total += seen.size();
		}
		qInfo() << "Checked" << total << "knob paths";
		// The switches that had no parent before. Each instrument track has an
		// arpeggio switch. If no instrument plugin loaded, there is no instrument track.
		if (!loaded.isEmpty()) { QVERIFY(switches.contains("Arpeggio enabled")); }
		for (const auto* name : {"Osc 1 wavetable enabled", "Osc 2 wavetable enabled", "Osc 3 wavetable enabled"})
		{
			if (loaded.contains("tripleoscillator")) { QCOMPARE(switches.count(name), 1); }
		}
	}

	void listParamsOfClip()
	{
		addMidiClip(addInstrumentTrack("Bass"), 0);
		const auto error = fail("list_params", {{"target", "tracks/\"Bass\"/clips/0"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_object"));
	}

	void listPluginsHasTripleOscillator()
	{
		if (!hasTripleOscillator(addInstrumentTrack("Probe")))
		{
			QSKIP("TripleOscillator cannot load in this test executable");
		}
		const auto plugins = ok("list_plugins")["plugins"].toArray();
		auto found = QJsonObject{};
		for (const auto& p : plugins)
		{
			if (p.toObject()["name"] == "tripleoscillator") { found = p.toObject(); }
		}
		QCOMPARE(found["display_name"].toString(), QString("TripleOscillator"));
		QVERIFY(!found["description"].toString().isEmpty());
		QCOMPARE(found["needs_file"].toBool(), false);
		QVERIFY(found["file_types"].isArray());
	}

	// -----------------------------------------------------------------------
	// Edit methods
	// -----------------------------------------------------------------------

	void methodsListTheEditMethods()
	{
		const auto methods = ControlApi::methods();
		for (const auto* name : {"add_instrument_track", "remove_track", "rename_track", "edit_track", "add_midi_clip", "edit_clip",
			"remove_clip", "set_notes", "set_param"})
		{
			QVERIFY2(methods.contains(name), name);
		}
	}

	void addInstrumentTrackByNameOrDisplayName()
	{
		if (!hasTripleOscillator(addInstrumentTrack("Probe")))
		{
			QSKIP("TripleOscillator cannot load in this test executable");
		}
		const auto track = ok("add_instrument_track", {{"plugin", "TRIPLEoscillator"}});
		QCOMPARE(track["index"].toInt(), 1);
		QCOMPARE(track["type"].toString(), QString("instrument"));
		QCOMPARE(track["name"].toString(), QString("TripleOscillator"));
		QCOMPARE(track["path"].toString(), QString("tracks/\"TripleOscillator\""));
		QVERIFY(track["handle"].toString().startsWith(m_api->gen() + ":track:"));
		QCOMPARE(track["instrument"].toObject()["name"].toString(), QString("tripleoscillator"));

		const auto named = ok("add_instrument_track", {{"plugin", "tripleoscillator"}, {"name", "Lead"}});
		QCOMPARE(named["name"].toString(), QString("Lead"));
		QCOMPARE(named["index"].toInt(), 2);
		QCOMPARE(Engine::getSong()->tracks().back()->name(), QString("Lead"));
	}

	void addInstrumentTrackWithUnknownPlugin()
	{
		const auto before = Engine::getSong()->tracks().size();
		const auto error = fail("add_instrument_track", {{"plugin", "nope"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("unknown_plugin"));
		QCOMPARE(error.data["param"].toString(), QString("plugin"));
		QVERIFY(error.data["valid"].isArray());
		QCOMPARE(Engine::getSong()->tracks().size(), before);
	}

	void removeTrack()
	{
		addInstrumentTrack("Bass");
		addInstrumentTrack("Lead");
		auto* lead = Engine::getSong()->tracks().back();
		const auto handle = ok("list_tracks", {{"track", "tracks/\"Lead\""}})["tracks"].toArray()[0]
			.toObject()["handle"].toString();

		auto hooked = QList<Track*>{};
		m_api->setTrackViewRemover([&](Track* track) { hooked << track; });
		const auto result = ok("remove_track", {{"track", handle}});
		m_api->setTrackViewRemover(nullptr);

		const auto removed = result["removed"].toObject();
		QCOMPARE(removed["handle"].toString(), handle);
		QCOMPARE(removed["path"].toString(), QString("tracks/\"Lead\""));
		QCOMPARE(removed["name"].toString(), QString("Lead"));
		QCOMPARE(hooked, QList<Track*>{lead});
		QCOMPARE(Engine::getSong()->tracks().size(), std::size_t{1});

		const auto error = fail("list_tracks", {{"track", handle}});
		QCOMPARE(error.data["reason"].toString(), QString("not_found"));
	}

	void removeTrackOfEveryKind()
	{
		addInstrumentTrack("Bass");
		Track::create(Track::Type::Sample, Engine::getSong())->setName("Drums");
		Track::create(Track::Type::Pattern, Engine::getSong())->setName("Beat");
		Track::create(Track::Type::Automation, Engine::getSong())->setName("Sweep");

		auto hooked = QList<Track*>{};
		m_api->setTrackViewRemover([&](Track* track) { hooked << track; });
		for (const auto& [name, type] : std::vector<std::pair<QString, QString>>{
			{"Drums", "sample"}, {"Beat", "pattern"}, {"Sweep", "automation"}})
		{
			const auto removed = ok("remove_track", {{"track", QString("tracks/\"%1\"").arg(name)}})["removed"]
				.toObject();
			QCOMPARE(removed["name"].toString(), name);
			QCOMPARE(removed["type"].toString(), type);
			QCOMPARE(removed["path"].toString(), QString("tracks/\"%1\"").arg(name));
		}
		m_api->setTrackViewRemover(nullptr);

		QCOMPARE(hooked.size(), 3);
		QCOMPARE(Engine::getSong()->tracks().size(), std::size_t{1});
		QCOMPARE(Engine::getSong()->tracks().front()->name(), QString("Bass"));
	}

	void removePatternTrackDeletesItsPatternEditorClips()
	{
		// The Pattern Editor track gets one clip for each pattern track
		Track::create(Track::Type::Pattern, Engine::getSong())->setName("Verse");
		Track::create(Track::Type::Pattern, Engine::getSong())->setName("Chorus");
		auto* row = Track::create(Track::Type::Instrument, Engine::patternStore());
		QCOMPARE(row->numOfClips(), 2);
		auto* chorusClip = row->getClip(1);

		const auto removed = ok("remove_track", {{"track", "tracks/\"Verse\""}})["removed"].toObject();
		QCOMPARE(removed["type"].toString(), QString("pattern"));

		// The Pattern Editor track stays, with only the clip of the other pattern
		QCOMPARE(Engine::patternStore()->tracks().size(), std::size_t{1});
		QCOMPARE(row->numOfClips(), 1);
		QCOMPARE(row->getClip(0), chorusClip);
		QCOMPARE(dynamic_cast<PatternTrack*>(Engine::getSong()->tracks().front())->patternIndex(), 0);
	}

	void removeTrackAtOnceAfterSingleStreamInstrument()
	{
		// The play handle of a single-stream instrument stays in the queue of new
		// play handles until the next audio period. Remove the track before that,
		// then let the audio thread run: it must not play the deleted instrument.
		for (int i = 0; i < 5; ++i)
		{
			const auto reply = m_api->call("add_instrument_track", {{"plugin", "opulenz"}});
			if (!reply.ok) { QSKIP("OpulenZ did not load"); }
			ok("remove_track", {{"track", "tracks/0"}});
		}
		QTest::qWait(100);
		QVERIFY(Engine::getSong()->tracks().empty());
	}

	void renameTrack()
	{
		addInstrumentTrack("Bass");
		Track::create(Track::Type::Sample, Engine::getSong())->setName("Drums");
		const auto handle = ok("list_tracks", {{"track", "tracks/1"}})["tracks"].toArray()[0]
			.toObject()["handle"].toString();
		Engine::projectJournal()->clearJournal();

		const auto track = ok("rename_track", {{"track", "tracks/\"Drums\""}, {"name", "Breaks"}});
		QCOMPARE(track["handle"].toString(), handle);
		QCOMPARE(track["path"].toString(), QString("tracks/\"Breaks\""));
		QCOMPARE(track["name"].toString(), QString("Breaks"));
		QCOMPARE(track["index"].toInt(), 1);
		QCOMPARE(track["type"].toString(), QString("sample"));
		QCOMPARE(Engine::getSong()->tracks().back()->name(), QString("Breaks"));

		// One undo step restores the old name
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(Engine::getSong()->tracks().back()->name(), QString("Drums"));
	}

	void renameTrackOfEveryKind()
	{
		Track::create(Track::Type::Pattern, Engine::getSong())->setName("Beat");
		Track::create(Track::Type::Automation, Engine::getSong())->setName("Sweep");
		QCOMPARE(ok("rename_track", {{"track", "tracks/0"}, {"name", "Groove"}})["name"].toString(), QString("Groove"));
		QCOMPARE(ok("rename_track", {{"track", "tracks/1"}, {"name", " Filter "}})["name"].toString(),
			QString(" Filter "));
		QCOMPARE(Engine::getSong()->tracks().front()->name(), QString("Groove"));
		QCOMPARE(Engine::getSong()->tracks().back()->name(), QString(" Filter "));
	}

	void renameTrackToSameNameIsNoOp()
	{
		addInstrumentTrack("Bass");
		Engine::projectJournal()->clearJournal();
		QCOMPARE(ok("rename_track", {{"track", "tracks/0"}, {"name", "Bass"}})["name"].toString(), QString("Bass"));
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void renameTrackToDuplicateName()
	{
		addInstrumentTrack("Bass");
		addInstrumentTrack("Lead");
		ok("rename_track", {{"track", "tracks/1"}, {"name", "Bass"}});
		const auto error = fail("list_tracks", {{"track", "tracks/\"Bass\""}});
		QCOMPARE(error.data["reason"].toString(), QString("ambiguous_path"));
	}

	void renameTrackBadName()
	{
		addInstrumentTrack("Bass");
		Engine::projectJournal()->clearJournal();
		for (const auto& name : {QString(""), QString("   "), QString("\t")})
		{
			const auto error = fail("rename_track", {{"track", "tracks/0"}, {"name", name}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["reason"].toString(), QString("bad_value"));
			QCOMPARE(error.data["param"].toString(), QString("name"));
		}
		auto error = fail("rename_track", {{"track", "tracks/0"}, {"name", 3}});
		QCOMPARE(error.data["param"].toString(), QString("name"));
		error = fail("rename_track", {{"track", "tracks/0"}});
		QCOMPARE(error.data["param"].toString(), QString("name"));
		QCOMPARE(Engine::getSong()->tracks().front()->name(), QString("Bass"));
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void addMidiClipAutoResizes()
	{
		addInstrumentTrack("Bass");
		addMidiClip(Engine::getSong()->tracks().back(), 0);
		Engine::projectJournal()->clearJournal();

		const auto clip = ok("add_midi_clip", {{"track", "tracks/\"Bass\""}, {"start", 200}});
		QCOMPARE(clip["index"].toInt(), 1);
		QCOMPARE(clip["path"].toString(), QString("tracks/\"Bass\"/clips/1"));
		QVERIFY(clip["handle"].toString().startsWith(m_api->gen() + ":clip:"));
		QCOMPARE(clip["kind"].toString(), QString("midi"));
		QCOMPARE(clip["start"].toInt(), 200);
		QCOMPARE(clip["length"].toInt(), 192);
		QCOMPARE(clip["note_count"].toInt(), 0);

		// One undo step on the track removes the clip
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(Engine::getSong()->tracks().back()->numOfClips(), 1);
	}

	void addMidiClipWithLength()
	{
		addInstrumentTrack("Bass");
		const auto clip = ok("add_midi_clip", {{"track", "tracks/0"}, {"start", 0}, {"length", 96}});
		QCOMPARE(clip["length"].toInt(), 96);
		ok("set_notes", {{"clip", clip["handle"]}, {"add", QJsonArray{QJsonObject{
			{"start", 0}, {"length", 400}, {"key", 60}}}}});
		QCOMPARE(ok("list_clips", {{"track", "tracks/0"}})["clips"].toArray()[0].toObject()["length"].toInt(), 96);
	}

	void addMidiClipBadParams()
	{
		addInstrumentTrack("Bass");
		Track::create(Track::Type::Sample, Engine::getSong())->setName("Drums");

		auto error = fail("add_midi_clip", {{"track", "tracks/\"Drums\""}, {"start", 0}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_track_type"));

		for (const auto& params : {
			QJsonObject{{"track", "tracks/0"}, {"start", -1}},
			QJsonObject{{"track", "tracks/0"}, {"start", 1.5}},
			QJsonObject{{"track", "tracks/0"}, {"start", "0"}},
			QJsonObject{{"track", "tracks/0"}},
			QJsonObject{{"track", "tracks/0"}, {"start", 0}, {"length", 0}}})
		{
			error = fail("add_midi_clip", params);
			QCOMPARE(error.code, int{ControlError::InvalidParams});
		}
		QCOMPARE(Engine::getSong()->tracks().front()->numOfClips(), 0);
	}

	void setNotesReplace()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 0);
		clip->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);
		Engine::projectJournal()->clearJournal();

		const auto result = ok("set_notes", {{"clip", "tracks/\"Bass\"/clips/0"}, {"replace", QJsonArray{
			QJsonObject{{"start", 96}, {"length", 48}, {"key", 64}, {"volume", 150}, {"pan", -30}},
			QJsonObject{{"start", 0}, {"length", 24}, {"key", 67}}}}});
		QCOMPARE(result["added"].toInt(), 2);
		QCOMPARE(result["removed"].toInt(), 1);
		QCOMPARE(result["note_count"].toInt(), 2);
		QCOMPARE(result["clip"].toObject()["path"].toString(), QString("tracks/\"Bass\"/clips/0"));
		QVERIFY(result["clip"].toObject().contains("handle"));
		QCOMPARE(result["clip"].toObject()["length"].toInt(), 192);
		QVERIFY(!result.contains("notes"));

		const auto notes = ok("get_notes", {{"clip", "tracks/\"Bass\"/clips/0"}})["notes"].toArray();
		QCOMPARE(notes.size(), 2);
		QCOMPARE(notes[0].toObject()["key"].toInt(), 67);
		QCOMPARE(notes[0].toObject()["volume"].toInt(), 100);
		QCOMPARE(notes[0].toObject()["pan"].toInt(), 0);
		QCOMPARE(notes[1].toObject()["volume"].toInt(), 150);
		QCOMPARE(notes[1].toObject()["pan"].toInt(), -30);

		// One call is one undo step
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->notes().size(), std::size_t{1});
		QCOMPARE(clip->notes()[0]->key(), 60);
	}

	void setNotesReplaceEmptyClearsAndTakesCheckpoint()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 0);
		Engine::projectJournal()->clearJournal();
		const auto result = ok("set_notes", {{"clip", "tracks/0/clips/0"}, {"replace", QJsonArray{}}});
		QCOMPARE(result["note_count"].toInt(), 0);
		QVERIFY(Engine::projectJournal()->canUndo());
		QCOMPARE(clip->notes().size(), std::size_t{0});
	}

	void setNotesMoveIsRemoveThenAdd()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 0);
		clip->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);
		clip->addNote(Note{TimePos{48}, TimePos{48}, 62}, false);
		Engine::projectJournal()->clearJournal();

		// Move key 60 from 0 to 48 and make it longer, in one call
		const auto result = ok("set_notes", {{"clip", "tracks/0/clips/0"},
			{"remove", QJsonArray{QJsonObject{{"start", 0}, {"key", 60}}}},
			{"add", QJsonArray{QJsonObject{{"start", 48}, {"length", 96}, {"key", 60}}}}});
		QCOMPARE(result["removed"].toInt(), 1);
		QCOMPARE(result["added"].toInt(), 1);
		QCOMPARE(result["note_count"].toInt(), 2);

		const auto notes = ok("get_notes", {{"clip", "tracks/0/clips/0"}})["notes"].toArray();
		QCOMPARE(notes[0].toObject()["start"].toInt(), 48);
		QCOMPARE(notes[0].toObject()["key"].toInt(), 60);
		QCOMPARE(notes[0].toObject()["length"].toInt(), 96);

		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->notes()[0]->pos().getTicks(), 0);
	}

	void setNotesRemoveEveryMatch()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 0);
		clip->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);
		clip->addNote(Note{TimePos{96}, TimePos{0}, 60}, false);
		clip->addNote(Note{TimePos{48}, TimePos{0}, 64}, false);
		const auto result = ok("set_notes", {{"clip", "tracks/0/clips/0"},
			{"remove", QJsonArray{QJsonObject{{"start", 0}, {"key", 60}}}}});
		QCOMPARE(result["removed"].toInt(), 2);
		QCOMPARE(result["note_count"].toInt(), 1);
	}

	void setNotesNothingToDoTakesNoCheckpoint()
	{
		addMidiClip(addInstrumentTrack("Bass"), 0);
		Engine::projectJournal()->clearJournal();
		for (const auto& params : {
			QJsonObject{{"clip", "tracks/0/clips/0"}},
			QJsonObject{{"clip", "tracks/0/clips/0"}, {"add", QJsonArray{}}, {"remove", QJsonArray{}}}})
		{
			const auto result = ok("set_notes", params);
			QCOMPARE(result["added"].toInt(), 0);
			QCOMPARE(result["removed"].toInt(), 0);
		}
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setNotesErrorsChangeNothing_data()
	{
		QTest::addColumn<QJsonObject>("params");
		QTest::addColumn<int>("code");
		QTest::addColumn<QString>("reason");

		const auto note = [](int start, int length, int key) {
			return QJsonObject{{"start", start}, {"length", length}, {"key", key}};
		};
		const auto clip = QString("tracks/0/clips/0");
		const auto bad = int{ControlError::InvalidParams};

		QTest::newRow("replace with add") << QJsonObject{{"clip", clip},
			{"replace", QJsonArray{}}, {"add", QJsonArray{note(0, 10, 50)}}} << bad << QString("conflicting_params");
		QTest::newRow("note not found") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{note(0, 10, 50)}},
			{"remove", QJsonArray{QJsonObject{{"start", 0}, {"key", 60}}, QJsonObject{{"start", 5}, {"key", 60}}}}}
			<< bad << QString("note_not_found");
		QTest::newRow("duplicate with remaining note") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{note(0, 10, 50), note(0, 10, 60)}}} << bad << QString("duplicate_note");
		QTest::newRow("duplicate in add") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{note(0, 10, 50), note(0, 20, 50)}}} << bad << QString("duplicate_note");
		QTest::newRow("duplicate in replace") << QJsonObject{{"clip", clip},
			{"replace", QJsonArray{note(0, 10, 50), note(0, 20, 50)}}} << bad << QString("duplicate_note");
		QTest::newRow("key too high") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{note(0, 10, 50), note(0, 10, 128)}}} << bad << QString("bad_note");
		QTest::newRow("zero length") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{note(0, 0, 50)}}} << bad << QString("bad_note");
		QTest::newRow("negative start") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{note(-1, 10, 50)}}} << bad << QString("bad_note");
		QTest::newRow("volume too high") << QJsonObject{{"clip", clip}, {"add", QJsonArray{
			QJsonObject{{"start", 0}, {"length", 10}, {"key", 50}, {"volume", 201}}}}} << bad << QString("bad_note");
		QTest::newRow("unknown field") << QJsonObject{{"clip", clip}, {"add", QJsonArray{
			QJsonObject{{"start", 0}, {"length", 10}, {"key", 50}, {"velocity", 100}}}}} << bad << QString("bad_note");
		QTest::newRow("not an array") << QJsonObject{{"clip", clip}, {"add", note(0, 10, 50)}} << bad << QString("");
	}

	void setNotesErrorsChangeNothing()
	{
		QFETCH(QJsonObject, params);
		QFETCH(int, code);
		QFETCH(QString, reason);

		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 0);
		clip->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);
		Engine::projectJournal()->clearJournal();

		const auto error = fail("set_notes", params);
		QCOMPARE(error.code, code);
		if (!reason.isEmpty()) { QCOMPARE(error.data["reason"].toString(), reason); }
		QVERIFY(error.data.contains("param"));
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->notes().size(), std::size_t{1});
		QCOMPARE(clip->notes()[0]->key(), 60);
	}

	void setNotesOnSampleClip()
	{
		auto* track = Track::create(Track::Type::Sample, Engine::getSong());
		track->setName("Drums");
		track->createClip(TimePos{0});
		const auto error = fail("set_notes", {{"clip", "tracks/\"Drums\"/clips/0"}, {"replace", QJsonArray{}}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_clip_kind"));
	}

	void editClipMovesResizesRenamesMutes()
	{
		auto* track = addInstrumentTrack("Bass");
		auto* clip = addMidiClip(track, 0);
		clip->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);
		addMidiClip(track, 384);
		const auto handle = ok("list_clips", {{"track", "tracks/0"}})["clips"].toArray()[0]
			.toObject()["handle"].toString();
		Engine::projectJournal()->clearJournal();
		QSignalSpy moved(clip, &Clip::positionChanged);
		QSignalSpy resized(clip, &Clip::lengthChanged);

		const auto result = ok("edit_clip", {{"clip", handle}, {"start", 768}, {"length", 96}, {"name", "Fill"},
			{"muted", true}});
		QCOMPARE(result["handle"].toString(), handle);
		QCOMPARE(result["index"].toInt(), 1);
		QCOMPARE(result["path"].toString(), QString("tracks/\"Bass\"/clips/1"));
		QCOMPARE(result["kind"].toString(), QString("midi"));
		QCOMPARE(result["start"].toInt(), 768);
		QCOMPARE(result["length"].toInt(), 96);
		QCOMPARE(result["name"].toString(), QString("Fill"));
		QCOMPARE(result["muted"].toBool(), true);
		QCOMPARE(moved.count(), 1);
		QCOMPARE(resized.count(), 1);

		// A new note does not resize the clip: the API turns auto-resize off
		ok("set_notes", {{"clip", handle}, {"add", QJsonArray{QJsonObject{{"start", 192}, {"length", 48}, {"key", 62}}}}});
		QCOMPARE(clip->length().getTicks(), 96);
		Engine::projectJournal()->undo();

		// One undo step restores all four values
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->startPosition().getTicks(), 0);
		QCOMPARE(clip->length().getTicks(), 192);
		QCOMPARE(clip->name(), QString());
		QVERIFY(!clip->isMuted());
		QCOMPARE(ok("get_notes", {{"clip", handle}})["notes"].toArray().size(), 1);
	}

	void editClipOfEveryKind()
	{
		auto* drums = Track::create(Track::Type::Sample, Engine::getSong());
		drums->setName("Drums");
		drums->createClip(TimePos{0});
		auto* beat = Track::create(Track::Type::Pattern, Engine::getSong());
		beat->setName("Beat");
		beat->createClip(TimePos{0});
		Engine::projectJournal()->clearJournal();

		for (const auto& [name, kind] : std::vector<std::pair<QString, QString>>{
			{"Drums", "sample"}, {"Beat", "pattern"}})
		{
			const auto result = ok("edit_clip", {{"clip", QString("tracks/\"%1\"/clips/0").arg(name)},
				{"start", 192}, {"length", 384}, {"name", "Verse"}, {"muted", true}});
			QCOMPARE(result["kind"].toString(), kind);
			QCOMPARE(result["start"].toInt(), 192);
			QCOMPARE(result["length"].toInt(), 384);
			QCOMPARE(result["name"].toString(), QString("Verse"));
			QCOMPARE(result["muted"].toBool(), true);
		}
		QCOMPARE(beat->getClip(0)->length().getTicks(), 384);

		// Each call is one undo step
		Engine::projectJournal()->undo();
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(drums->getClip(0)->startPosition().getTicks(), 0);
		QCOMPARE(beat->getClip(0)->startPosition().getTicks(), 0);
		QVERIFY(!beat->getClip(0)->isMuted());
	}

	void editClipOneValue()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 96);
		Engine::projectJournal()->clearJournal();
		const auto result = ok("edit_clip", {{"clip", "tracks/0/clips/0"}, {"muted", true}});
		QCOMPARE(result["start"].toInt(), 96);
		QCOMPARE(result["length"].toInt(), 192);
		QVERIFY(clip->isMuted());
		QVERIFY(clip->getAutoResize());

		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QVERIFY(!clip->isMuted());
	}

	void editClipNoOpTakesNoCheckpoint()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 96);
		clip->setName("Riff");
		Engine::projectJournal()->clearJournal();
		ok("edit_clip", {{"clip", "tracks/0/clips/0"}, {"start", 96}, {"length", 192}, {"name", "Riff"},
			{"muted", false}});
		QVERIFY(!Engine::projectJournal()->canUndo());
		QVERIFY(clip->getAutoResize());
	}

	void editClipBadParams()
	{
		auto* clip = addMidiClip(addInstrumentTrack("Bass"), 0);
		Engine::projectJournal()->clearJournal();

		auto error = fail("edit_clip", {{"clip", "tracks/0/clips/0"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("no_params"));

		error = fail("edit_clip", {{"clip", "tracks/0"}, {"name", "x"}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_object"));

		for (const auto& [param, value] : std::vector<std::pair<QString, QJsonValue>>{
			{"start", -1}, {"start", 1.5}, {"length", 0}, {"name", 3}, {"muted", "yes"}, {"muted", 1},
			{"color", "red"}})
		{
			error = fail("edit_clip", {{"clip", "tracks/0/clips/0"}, {param, value}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["param"].toString(), param);
		}

		// An error changes nothing, and a valid value next to a bad one is not set
		error = fail("edit_clip", {{"clip", "tracks/0/clips/0"}, {"name", "Riff"}, {"length", -5}});
		QCOMPARE(error.data["param"].toString(), QString("length"));
		QCOMPARE(clip->name(), QString());
		QCOMPARE(clip->length().getTicks(), 192);
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void removeClipCanBeUndone()
	{
		auto* track = addInstrumentTrack("Bass");
		addMidiClip(track, 0)->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);
		addMidiClip(track, 384);
		const auto handle = ok("list_clips", {{"track", "tracks/0"}})["clips"].toArray()[0]
			.toObject()["handle"].toString();
		Engine::projectJournal()->clearJournal();
		QSignalSpy destroyed(track->getClip(0), &Clip::destroyedClip);

		const auto removed = ok("remove_clip", {{"clip", handle}})["removed"].toObject();
		QCOMPARE(removed["handle"].toString(), handle);
		QCOMPARE(removed["path"].toString(), QString("tracks/\"Bass\"/clips/0"));
		QCOMPARE(removed["kind"].toString(), QString("midi"));
		QCOMPARE(removed["start"].toInt(), 0);
		QCOMPARE(destroyed.count(), 1);
		QCOMPARE(track->numOfClips(), 1);
		QCOMPARE(track->getClip(0)->startPosition().getTicks(), 384);
		QCOMPARE(fail("get_notes", {{"clip", handle}}).data["reason"].toString(), QString("not_found"));

		// One undo step brings the clip back. The track checkpoint makes its clips
		// again with new journal ids (JournallingObject::restoreState reads no id),
		// so the old handle stays stale and the client must list again.
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(track->numOfClips(), 2);
		QCOMPARE(fail("get_notes", {{"clip", handle}}).data["reason"].toString(), QString("not_found"));
		const auto notes = ok("get_notes", {{"clip", "tracks/0/clips/0"}})["notes"].toArray();
		QCOMPARE(notes.size(), 1);
		QCOMPARE(notes[0].toObject()["key"].toInt(), 60);
	}

	void removeClipOfEveryKind()
	{
		auto* drums = Track::create(Track::Type::Sample, Engine::getSong());
		drums->setName("Drums");
		drums->createClip(TimePos{0});
		auto* beat = Track::create(Track::Type::Pattern, Engine::getSong());
		beat->setName("Beat");
		beat->createClip(TimePos{0});

		QCOMPARE(ok("remove_clip", {{"clip", "tracks/\"Drums\"/clips/0"}})["removed"].toObject()["kind"].toString(),
			QString("sample"));
		QCOMPARE(ok("remove_clip", {{"clip", "tracks/\"Beat\"/clips/0"}})["removed"].toObject()["kind"].toString(),
			QString("pattern"));
		QCOMPARE(drums->numOfClips(), 0);
		QCOMPARE(beat->numOfClips(), 0);
	}

	void removeClipBadParams()
	{
		addMidiClip(addInstrumentTrack("Bass"), 0);
		Engine::projectJournal()->clearJournal();
		auto error = fail("remove_clip", {{"clip", "tracks/0"}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_object"));
		error = fail("remove_clip", {{"clip", "tracks/0/clips/1"}});
		QCOMPARE(error.code, int{ControlError::NotFound});
		error = fail("remove_clip", {});
		QCOMPARE(error.data["param"].toString(), QString("clip"));
		QCOMPARE(Engine::getSong()->tracks().front()->numOfClips(), 1);
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void clipAndNoteEditsMarkTheProjectModified_data()
	{
		QTest::addColumn<QString>("method");
		QTest::addColumn<QJsonObject>("params");
		QTest::newRow("add_midi_clip") << "add_midi_clip" << QJsonObject{{"track", "tracks/0"}, {"start", 768}};
		QTest::newRow("set_notes") << "set_notes" << QJsonObject{{"clip", "tracks/0/clips/0"},
			{"add", QJsonArray{QJsonObject{{"start", 0}, {"length", 48}, {"key", 60}}}}};
		QTest::newRow("edit_clip") << "edit_clip" << QJsonObject{{"clip", "tracks/0/clips/0"}, {"name", "Riff"}};
		QTest::newRow("remove_clip") << "remove_clip" << QJsonObject{{"clip", "tracks/0/clips/0"}};
		QTest::newRow("rename_track") << "rename_track" << QJsonObject{{"track", "tracks/0"}, {"name", "Lead"}};
	}

	void clipAndNoteEditsMarkTheProjectModified()
	{
		QFETCH(QString, method);
		QFETCH(QJsonObject, params);
		newProjectWithNoFile();
		addMidiClip(addInstrumentTrack("Bass"), 0);
		QTemporaryDir dir;
		ok("save_project", {{"path", dir.filePath("song.mmp")}});
		QVERIFY(!Engine::getSong()->isModified());

		ok(method, params);
		QVERIFY(Engine::getSong()->isModified());
	}

	void setParamFloat()
	{
		addInstrumentTrack("Bass");
		Engine::projectJournal()->clearJournal();
		const auto knob = ok("set_param", {{"knob", "tracks/\"Bass\"/knobs/\"Volume\""}, {"value", 50}});
		QCOMPARE(knob["value"].toDouble(), 50.0);
		QCOMPARE(knob["path"].toString(), QString("tracks/\"Bass\"/knobs/\"Volume\""));
		QVERIFY(knob["handle"].toString().startsWith(m_api->gen() + ":knob:"));
		QCOMPARE(knob["type"].toString(), QString("float"));
		auto* track = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().back());
		QCOMPARE(track->volumeModel()->value(), 50.f);

		// By handle too, and one call is one undo step
		ok("set_param", {{"knob", knob["handle"]}, {"value", 70}});
		QCOMPARE(track->volumeModel()->value(), 70.f);
		Engine::projectJournal()->undo();
		QCOMPARE(track->volumeModel()->value(), 50.f);
		Engine::projectJournal()->undo();
		QCOMPARE(track->volumeModel()->value(), 100.f);
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setParamNoOpTakesNoCheckpoint()
	{
		addInstrumentTrack("Bass");
		Engine::projectJournal()->clearJournal();
		ok("set_param", {{"knob", "tracks/0/knobs/\"Volume\""}, {"value", 100}});
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setParamOutOfRange()
	{
		addInstrumentTrack("Bass");
		Engine::projectJournal()->clearJournal();
		const auto error = fail("set_param", {{"knob", "tracks/0/knobs/\"Volume\""}, {"value", 250}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("out_of_range"));
		QCOMPARE(error.data["param"].toString(), QString("value"));
		QCOMPARE(error.data["min"].toDouble(), 0.0);
		QCOMPARE(error.data["max"].toDouble(), 200.0);
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setParamBool()
	{
		addInstrumentTrack("Bass");
		auto* track = Engine::getSong()->tracks().back();
		auto knob = ok("set_param", {{"knob", "tracks/0/knobs/\"Mute\""}, {"value", true}});
		QCOMPARE(knob["value"].toBool(), true);
		QVERIFY(track->isMuted());
		ok("set_param", {{"knob", "tracks/0/knobs/\"Mute\""}, {"value", 0}});
		QVERIFY(!track->isMuted());
		const auto error = fail("set_param", {{"knob", "tracks/0/knobs/\"Mute\""}, {"value", 2}});
		QCOMPARE(error.data["param"].toString(), QString("value"));
	}

	void setParamIntMustBeWhole()
	{
		addInstrumentTrack("Bass");
		auto* track = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().back());
		auto* pitchRange = track->pitchRangeModel();
		const auto path = QString("tracks/0/knobs/\"%1\"").arg(pitchRange->displayName());
		const auto error = fail("set_param", {{"knob", path}, {"value", 2.5}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("not_whole"));
		const auto knob = ok("set_param", {{"knob", path}, {"value", 3}});
		QCOMPARE(knob["type"].toString(), QString("int"));
		QCOMPARE(knob["value"].toInt(), 3);
		QCOMPARE(pitchRange->value(), 3);
	}

	void setParamCombo()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto path = QString("tracks/0/knobs/\"Arpeggio\"/\"Arpeggio direction\"");
		auto knob = ok("set_param", {{"knob", path}, {"value", "down"}});
		QCOMPARE(knob["type"].toString(), QString("combo"));
		QCOMPARE(knob["value"].toInt(), 1);
		knob = ok("set_param", {{"knob", path}, {"value", 2}});
		QCOMPARE(knob["value"].toInt(), 2);

		auto error = fail("set_param", {{"knob", path}, {"value", "sideways"}});
		QCOMPARE(error.data["reason"].toString(), QString("unknown_option"));
		QVERIFY(error.data["options"].toArray().contains("Up"));
		error = fail("set_param", {{"knob", path}, {"value", 99}});
		QCOMPARE(error.data["reason"].toString(), QString("out_of_range"));
	}

	void setParamOnInstrumentKnob()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto path = QString("tracks/0/knobs/\"TripleOscillator\"/\"Osc 1 volume\"");
		const auto knob = ok("set_param", {{"knob", path}, {"value", 42}});
		QCOMPARE(knob["value"].toDouble(), 42.0);
		QCOMPARE(knob["path"].toString(), QString("tracks/\"Bass\"/knobs/\"TripleOscillator\"/\"Osc 1 volume\""));
	}

	void setParamNeedsAKnob()
	{
		auto* track = addInstrumentTrack("Bass");
		addMidiClip(track, 0);
		for (const auto* address : {"tracks/0", "tracks/0/clips/0", "tracks/0/knobs", "tracks/0/knobs/\"Envelopes/LFOs\""})
		{
			const auto error = fail("set_param", {{"knob", address}, {"value", 1}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["reason"].toString(), QString("wrong_object"));
		}
		const auto error = fail("set_param", {{"knob", "tracks/0/knobs/\"Nope\""}, {"value", 1}});
		QCOMPARE(error.data["reason"].toString(), QString("path_not_found"));
	}

	void setTempo()
	{
		const auto before = Engine::getSong()->getTempo();
		QVERIFY(before != 90);
		Engine::projectJournal()->clearJournal();
		const auto result = ok("set_tempo", {{"bpm", 90}});
		QCOMPARE(result["tempo"].toInt(), 90);
		QCOMPARE(Engine::getSong()->getTempo(), 90);
		Engine::projectJournal()->undo();
		QCOMPARE(Engine::getSong()->getTempo(), before);
	}

	void setTempoNoOpTakesNoCheckpoint()
	{
		Engine::projectJournal()->clearJournal();
		ok("set_tempo", {{"bpm", Engine::getSong()->getTempo()}});
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setTempoBadValues()
	{
		const auto before = Engine::getSong()->getTempo();
		auto error = fail("set_tempo", {{"bpm", 1000}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("out_of_range"));
		QCOMPARE(error.data["param"].toString(), QString("bpm"));
		QCOMPARE(error.data["min"].toInt(), 10);
		QCOMPARE(error.data["max"].toInt(), 999);
		error = fail("set_tempo", {{"bpm", 9}});
		QCOMPARE(error.data["reason"].toString(), QString("out_of_range"));
		error = fail("set_tempo", {{"bpm", 120.5}});
		QCOMPARE(error.data["reason"].toString(), QString("not_whole"));
		error = fail("set_tempo", {{"bpm", "fast"}});
		QCOMPARE(error.data["reason"].toString(), QString("bad_value"));
		QCOMPARE(Engine::getSong()->getTempo(), before);
	}

	void transportStateAndIdempotence()
	{
		auto* song = Engine::getSong();
		Engine::projectJournal()->clearJournal();

		auto transport = ok("transport", {{"action", "play"}});
		QCOMPARE(transport["state"].toString(), QString("playing"));
		QCOMPARE(transport["mode"].toString(), QString("song"));
		QVERIFY(transport.contains("position"));
		QVERIFY(song->isPlaying());
		QCOMPARE(ok("transport", {{"action", "play"}})["state"].toString(), QString("playing"));

		QCOMPARE(ok("transport", {{"action", "pause"}})["state"].toString(), QString("paused"));
		QCOMPARE(ok("transport", {{"action", "pause"}})["state"].toString(), QString("paused"));
		QVERIFY(song->isPaused());

		QCOMPARE(ok("transport", {{"action", "play"}})["state"].toString(), QString("playing"));
		QCOMPARE(ok("transport", {{"action", "stop"}})["state"].toString(), QString("stopped"));
		QCOMPARE(ok("transport", {{"action", "stop"}})["state"].toString(), QString("stopped"));
		QVERIFY(song->isStopped());

		// Pause does nothing when the song does not play
		QCOMPARE(ok("transport", {{"action", "pause"}})["state"].toString(), QString("stopped"));
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void transportPlaySwitchesFromAnotherMode()
	{
		auto* song = Engine::getSong();
		song->playPattern();
		QCOMPARE(song->playMode(), Song::PlayMode::Pattern);
		const auto transport = ok("transport", {{"action", "play"}});
		QCOMPARE(transport["mode"].toString(), QString("song"));
		QCOMPARE(transport["state"].toString(), QString("playing"));
		ok("transport", {{"action", "stop"}});
	}

	void transportSeek()
	{
		auto transport = ok("transport", {{"action", "seek"}, {"position", 384}});
		QCOMPARE(transport["state"].toString(), QString("stopped"));
		QCOMPARE(transport["position"].toInt(), 384);
		QCOMPARE(Engine::getSong()->getPlayPos(Song::PlayMode::Song).getTicks(), 384);

		transport = ok("transport", {{"action", "play"}, {"position", 96}});
		QCOMPARE(transport["state"].toString(), QString("playing"));
		QCOMPARE(transport["position"].toInt(), 96);
		ok("transport", {{"action", "stop"}});
	}

	void transportBadParams()
	{
		auto error = fail("transport", {{"action", "rewind"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("unknown_option"));
		QVERIFY(error.data["options"].toArray().contains("seek"));
		error = fail("transport", {{"action", "seek"}});
		QCOMPARE(error.data["param"].toString(), QString("position"));
		error = fail("transport", {{"action", "seek"}, {"position", -1}});
		QCOMPARE(error.data["param"].toString(), QString("position"));
		error = fail("transport", {{"action", "stop"}, {"position", 0}});
		QCOMPARE(error.data["param"].toString(), QString("position"));
		QVERIFY(Engine::getSong()->isStopped());
	}

	void setLoop()
	{
		auto& timeline = Engine::getSong()->getTimeline(Song::PlayMode::Song);
		Engine::projectJournal()->clearJournal();
		auto loop = ok("set_loop", {{"enabled", true}, {"begin", 192}, {"end", 768}});
		QCOMPARE(loop, (QJsonObject{{"enabled", true}, {"begin", 192}, {"end", 768}}));
		QVERIFY(timeline.loopEnabled());
		QCOMPARE(timeline.loopBegin().getTicks(), 192);
		QCOMPARE(timeline.loopEnd().getTicks(), 768);

		// Only the given params change
		loop = ok("set_loop", {{"end", 384}});
		QCOMPARE(loop, (QJsonObject{{"enabled", true}, {"begin", 192}, {"end", 384}}));
		loop = ok("set_loop", {{"enabled", false}});
		QCOMPARE(loop, (QJsonObject{{"enabled", false}, {"begin", 192}, {"end", 384}}));
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setLoopBadParams()
	{
		ok("set_loop", {{"begin", 192}, {"end", 384}});
		auto error = fail("set_loop");
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("no_params"));
		error = fail("set_loop", {{"end", 192}});
		QCOMPARE(error.data["reason"].toString(), QString("empty_loop"));
		error = fail("set_loop", {{"begin", 384}});
		QCOMPARE(error.data["reason"].toString(), QString("empty_loop"));
		error = fail("set_loop", {{"begin", -1}});
		QCOMPARE(error.data["param"].toString(), QString("begin"));
		error = fail("set_loop", {{"enabled", 1}});
		QCOMPARE(error.data["param"].toString(), QString("enabled"));
		const auto& timeline = Engine::getSong()->getTimeline(Song::PlayMode::Song);
		QCOMPARE(timeline.loopBegin().getTicks(), 192);
		QCOMPARE(timeline.loopEnd().getTicks(), 384);
	}

	void undoAndRedo()
	{
		addInstrumentTrack("Bass");
		auto* track = Engine::getSong()->tracks().back();
		Engine::projectJournal()->clearJournal();
		ok("set_param", {{"knob", "tracks/0/knobs/\"Volume\""}, {"value", 50}});
		ok("set_param", {{"knob", "tracks/0/knobs/\"Volume\""}, {"value", 25}});

		QCOMPARE(ok("undo"), QJsonObject{});
		auto* volume = dynamic_cast<InstrumentTrack*>(track)->volumeModel();
		QCOMPARE(volume->value(), 50.f);
		QCOMPARE(ok("undo"), QJsonObject{});
		QCOMPARE(volume->value(), 100.f);
		QCOMPARE(ok("redo"), QJsonObject{});
		QCOMPARE(volume->value(), 50.f);
	}

	void undoAndRedoWhenEmpty()
	{
		Engine::projectJournal()->clearJournal();
		auto error = fail("undo");
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("nothing_to_undo"));
		error = fail("redo");
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("nothing_to_redo"));
		error = fail("undo", {{"steps", 2}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
	}

	void saveProjectAsAndThenToCurrentFile()
	{
		newProjectWithNoFile();
		QTemporaryDir dir;
		auto* song = Engine::getSong();
		addInstrumentTrack("Bass");
		song->setModified();
		const auto path = dir.filePath("song");

		auto result = ok("save_project", {{"path", path}});
		QCOMPARE(result, (QJsonObject{{"file", path + ".mmp"}, {"modified", false}}));
		QVERIFY(QFileInfo(path + ".mmp").isFile());
		QCOMPARE(song->projectFileName(), path + ".mmp");
		QVERIFY(!song->isModified());
		QCOMPARE(ok("get_project_summary")["file"].toString(), path + ".mmp");

		// Save again to the current file, with or without its path
		song->setModified();
		result = ok("save_project");
		QCOMPARE(result, (QJsonObject{{"file", path + ".mmp"}, {"modified", false}}));
		QVERIFY(!song->isModified());
		ok("save_project", {{"path", path + ".mmp"}});

		// A compressed project
		result = ok("save_project", {{"path", dir.filePath("other.mmpz")}});
		QCOMPARE(result["file"].toString(), dir.filePath("other.mmpz"));
		QVERIFY(QFileInfo(dir.filePath("other.mmpz")).isFile());
	}

	void saveProjectWithNoFile()
	{
		newProjectWithNoFile();
		const auto error = fail("save_project");
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("no_file"));
	}

	void saveProjectToCurrentFileChecksItsExtension_data()
	{
		QTest::addColumn<QString>("name");
		QTest::newRow("other extension") << "song.xml";
		QTest::newRow("template") << "song.mpt";
	}

	void saveProjectToCurrentFileChecksItsExtension()
	{
		QFETCH(QString, name);
		newProjectWithNoFile();
		QTemporaryDir dir;
		const auto saved = dir.filePath("saved.mmp");
		ok("save_project", {{"path", saved}});
		const auto current = dir.filePath(name);
		QVERIFY(QFile::rename(saved, current));
		Engine::getSong()->loadProject(current);
		QCOMPARE(Engine::getSong()->projectFileName(), current);

		// LMMS would add .mmpz to song.xml and write a file that no check looked at
		const auto error = fail("save_project");
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("bad_extension"));
		QCOMPARE(error.data["file"].toString(), current);
		QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList{name});
	}

	void saveProjectNeedsOverwriteForAnotherFile()
	{
		newProjectWithNoFile();
		QTemporaryDir dir;
		const auto other = dir.filePath("other.mmp");
		{
			QFile file(other);
			QVERIFY(file.open(QIODevice::WriteOnly));
			file.write("old");
		}
		const auto error = fail("save_project", {{"path", other}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("file_exists"));
		QVERIFY(Engine::getSong()->projectFileName().isEmpty());

		ok("save_project", {{"path", other}, {"overwrite", true}});
		QCOMPARE(Engine::getSong()->projectFileName(), other);
		QVERIFY(QFileInfo(other).size() > 3);
	}

	void saveProjectBadPaths_data()
	{
		QTest::addColumn<QString>("path");
		QTest::addColumn<QString>("reason");
		QTest::newRow("relative") << "song.mmp" << "not_absolute";
		QTest::newRow("other extension") << "<dir>/song.txt" << "bad_extension";
		QTest::newRow("template") << "<dir>/song.mpt" << "bad_extension";
		QTest::newRow("upper case extension") << "<dir>/song.MMP" << "bad_extension";
		QTest::newRow("missing folder") << "<dir>/nope/song.mmp" << "folder_not_found";
		QTest::newRow("folder") << "<dir>/sub.mmp" << "not_a_file";
	}

	void saveProjectBadPaths()
	{
		newProjectWithNoFile();
		QFETCH(QString, path);
		QFETCH(QString, reason);
		QTemporaryDir dir;
		QVERIFY(QDir(dir.path()).mkdir("sub.mmp"));
		path.replace("<dir>", dir.path());
		const auto error = fail("save_project", {{"path", path}, {"overwrite", true}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), reason);
		QCOMPARE(error.data["param"].toString(), QString("path"));
		QVERIFY(Engine::getSong()->projectFileName().isEmpty());
	}

	void saveProjectRefusesSymlink()
	{
		newProjectWithNoFile();
#ifdef LMMS_BUILD_WIN32
		QSKIP("Windows needs extra rights to make a symlink");
#else
		QTemporaryDir dir;
		const auto real = dir.filePath("real.mmp");
		const auto link = dir.filePath("link.mmp");
		{
			QFile file(real);
			QVERIFY(file.open(QIODevice::WriteOnly));
		}
		QVERIFY(QFile::link(real, link));
		const auto error = fail("save_project", {{"path", link}, {"overwrite", true}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("symlink"));
		QCOMPARE(QFileInfo(real).size(), 0);
#endif
	}

	// -----------------------------------------------------------------------
	// open_project
	// -----------------------------------------------------------------------

	//! True if TripleOscillator loads (see hasTripleOscillator). If it does not
	//! load, a saved track has the plugin "dummy", and the load of the song gives
	//! the error "Plugin not found: dummy".
	bool hasInstruments()
	{
		auto* track = addInstrumentTrack("Probe");
		const auto loaded = hasTripleOscillator(track);
		delete track;
		Engine::projectJournal()->clearJournal();
		return loaded;
	}

	//! Saves a song with the tracks "Bass" and "Lead" to @p file and makes an
	//! unmodified current song in the same folder. See currentSong().
	QString saveSongAndMakeAnother(const QString& file)
	{
		addInstrumentTrack("Bass");
		addInstrumentTrack("Lead");
		ok("save_project", {{"path", file}});
		return currentSong(QFileInfo(file).dir().filePath("current.mmp"));
	}

	//! Makes the current song: one track "Current", saved to @p file, so it is
	//! not modified, and no undo steps. Gives @p file.
	QString currentSong(const QString& file)
	{
		auto* song = Engine::getSong();
		song->clearProject();
		auto* track = Track::create(Track::Type::Instrument, song);
		track->setName("Current");
		ok("save_project", {{"path", file}, {"overwrite", true}});
		Engine::projectJournal()->clearJournal();
		[&] { QVERIFY(!song->isModified()); }();
		return file;
	}

	QStringList trackNames()
	{
		auto names = QStringList{};
		for (const auto& track : ok("list_tracks")["tracks"].toArray())
		{
			names << track.toObject()["name"].toString();
		}
		return names;
	}

	//! Reads the saved song @p file, lets @p edit change it and writes it back
	static void editSavedSong(const QString& file, const std::function<void(QDomDocument&)>& edit)
	{
		auto doc = QDomDocument{};
		{
			QFile in(file);
			[&] { QVERIFY(in.open(QIODevice::ReadOnly)); }();
			[&] { QVERIFY(bool(doc.setContent(&in))); }();
		}
		edit(doc);
		QFile out(file);
		[&] { QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate)); }();
		out.write(doc.toByteArray());
	}

	static void writeBytes(const QString& file, const QByteArray& bytes)
	{
		QFile out(file);
		[&] { QVERIFY(out.open(QIODevice::WriteOnly)); }();
		out.write(bytes);
	}

	void methodsListOpenProject()
	{
		QVERIFY(ControlApi::methods().contains("open_project"));
	}

	//! open_project loads a saved song in place of the current song, with no
	//! undo step, and stops the playback
	void openProjectLoadsSavedSong()
	{
		if (!hasInstruments()) { QSKIP("TripleOscillator cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmp");
		saveSongAndMakeAnother(file);
		auto* song = Engine::getSong();
		QCOMPARE(trackNames(), QStringList{"Current"});
		const auto oldGen = m_api->gen();
		song->playSong();
		QVERIFY(song->isPlaying());

		const auto result = ok("open_project", {{"path", file}});
		QCOMPARE(result["file"].toString(), file);
		QCOMPARE(result["gen"].toString(), m_api->gen());
		QVERIFY(m_api->gen() != oldGen);
		QCOMPARE(result["load_errors"].toArray(), QJsonArray{});
		QCOMPARE(result.size(), 3);

		QCOMPARE(trackNames(), (QStringList{"Bass", "Lead"}));
		QCOMPARE(song->projectFileName(), file);
		QCOMPARE(ok("get_project_summary")["file"].toString(), file);
		QVERIFY(!song->isModified());
		QVERIFY(!song->isPlaying());
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void openProjectLoadsCompressedSong()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmpz");
		saveSongAndMakeAnother(file);
		QCOMPARE(ok("open_project", {{"path", file}})["file"].toString(), file);
		QCOMPARE(trackNames(), (QStringList{"Bass", "Lead"}));
	}

	//! The handles of the old song are stale after the open
	void openProjectMakesOldHandlesStale()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmp");
		saveSongAndMakeAnother(file);
		const auto handle = ok("list_tracks")["tracks"].toArray()[0].toObject()["handle"].toString();

		const auto gen = ok("open_project", {{"path", file}})["gen"].toString();
		const auto error = fail("list_tracks", {{"track", handle}});
		QCOMPARE(error.code, int{ControlError::NotFound});
		QCOMPARE(error.data["reason"].toString(), QString("project_replaced"));
		// The handles of the new song have the new gen
		QVERIFY(ok("list_tracks")["tracks"].toArray()[0].toObject()["handle"].toString().startsWith(gen + ":"));
	}

	//! A modified song is not replaced unless the call sets 'discard'
	void openProjectRefusesUnsavedChanges()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmp");
		saveSongAndMakeAnother(file);
		auto* song = Engine::getSong();
		song->setModified();
		const auto gen = m_api->gen();

		auto error = fail("open_project", {{"path", file}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("unsaved_changes"));
		QCOMPARE(error.data["modified"].toBool(), true);
		QCOMPARE(error.data["recovered"].toBool(), false);
		error = fail("open_project", {{"path", file}, {"discard", false}});
		QCOMPARE(error.data["reason"].toString(), QString("unsaved_changes"));
		QCOMPARE(trackNames(), QStringList{"Current"});
		QVERIFY(song->isModified());
		QCOMPARE(m_api->gen(), gen);

		error = fail("open_project", {{"path", file}, {"discard", "yes"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["param"].toString(), QString("discard"));

		ok("open_project", {{"path", file}, {"discard", true}});
		QCOMPARE(trackNames(), (QStringList{"Bass", "Lead"}));
		QVERIFY(!song->isModified());
	}

	//! A song from a recovered session is not saved, so it counts as an unsaved
	//! change. A discard ends the recovered session.
	void openProjectRefusesRecoveredSession()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmp");
		saveSongAndMakeAnother(file);
		auto recovered = true;
		m_api->setSessionHooks({[&] { return recovered; }, [&] { recovered = false; }});

		const auto error = fail("open_project", {{"path", file}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("unsaved_changes"));
		QCOMPARE(error.data["modified"].toBool(), false);
		QCOMPARE(error.data["recovered"].toBool(), true);
		QCOMPARE(trackNames(), QStringList{"Current"});
		QVERIFY(recovered);

		ok("open_project", {{"path", file}, {"discard", true}});
		QCOMPARE(trackNames(), (QStringList{"Bass", "Lead"}));
		QVERIFY(!recovered);
		m_api->setSessionHooks({});
	}

	void openProjectBadFiles_data()
	{
		QTest::addColumn<QString>("name");
		QTest::addColumn<int>("code");
		QTest::addColumn<QString>("reason");
		const auto param = int{ControlError::InvalidParams};
		const auto notAllowed = int{ControlError::NotAllowed};
		QTest::newRow("relative") << "relative" << param << "not_absolute";
		QTest::newRow("no extension") << "song" << param << "bad_extension";
		QTest::newRow("other extension") << "song.txt" << param << "bad_extension";
		QTest::newRow("template") << "song.mpt" << param << "bad_extension";
		QTest::newRow("missing file") << "missing.mmp" << param << "file_not_found";
		QTest::newRow("folder") << "sub.mmp" << param << "not_a_file";
		QTest::newRow("symbolic link") << "link.mmp" << notAllowed << "symlink";
		QTest::newRow("not readable") << "locked.mmp" << notAllowed << "not_readable";
		QTest::newRow("not XML") << "text.mmp" << notAllowed << "not_a_project";
		QTest::newRow("not XML, compressed") << "text.mmpz" << notAllowed << "not_a_project";
		QTest::newRow("instrument preset") << "preset.mmp" << notAllowed << "not_a_song";
		QTest::newRow("local plugin path") << "local.mmp" << notAllowed << "local_plugins";
	}

	//! A file that cannot open as a song gives an error and changes nothing,
	//! also when the call sets 'discard'
	void openProjectBadFiles()
	{
		QFETCH(QString, name);
		QFETCH(int, code);
		QFETCH(QString, reason);
		QTemporaryDir dir;
		const auto good = dir.filePath("good.mmp");
		addInstrumentTrack("Bass");
		ok("save_project", {{"path", good}});
		QVERIFY(QDir(dir.path()).mkdir("sub.mmp"));
		writeBytes(dir.filePath("text.mmp"), "This is not a song.");
		writeBytes(dir.filePath("text.mmpz"), qCompress(QByteArray("This is not a song.")));
		QVERIFY(QFile::copy(good, dir.filePath("locked.mmp")));
		// On Windows, setPermissions() cannot remove the read permission. Then the
		// file stays readable, and the "not readable" row skips below.
#ifndef LMMS_BUILD_WIN32
		QVERIFY(QFile::setPermissions(dir.filePath("locked.mmp"), QFileDevice::Permissions{}));
#endif
		QVERIFY(QFile::copy(good, dir.filePath("preset.mmp")));
		editSavedSong(dir.filePath("preset.mmp"), [](QDomDocument& doc) {
			doc.documentElement().setAttribute("type", "instrumenttracksettings");
		});
		QVERIFY(QFile::copy(good, dir.filePath("local.mmp")));
		editSavedSong(dir.filePath("local.mmp"), [](QDomDocument& doc) {
			doc.elementsByTagName("instrument").at(0).toElement().setAttribute("plugin", "local:evil.so");
		});
#ifndef LMMS_BUILD_WIN32
		QVERIFY(QFile::link(good, dir.filePath("link.mmp")));
#endif
		if (name == "link.mmp" && !QFileInfo(dir.filePath(name)).isSymLink()) { QSKIP("No symbolic link"); }
		if (name == "locked.mmp" && QFileInfo(dir.filePath(name)).isReadable()) { QSKIP("The file stays readable"); }

		const auto current = currentSong(dir.filePath("current.mmp"));
		auto* song = Engine::getSong();
		song->setModified();
		const auto gen = m_api->gen();
		const auto path = name == "relative" ? QString("song.mmp") : dir.filePath(name);
		const auto error = fail("open_project", {{"path", path}, {"discard", true}});
		QCOMPARE(error.code, code);
		QCOMPARE(error.data["reason"].toString(), reason);
		if (code == ControlError::InvalidParams) { QCOMPARE(error.data["param"].toString(), QString("path")); }
		else { QCOMPARE(error.data["file"].toString(), path); }

		QCOMPARE(trackNames(), QStringList{"Current"});
		QCOMPARE(song->projectFileName(), current);
		QVERIFY(song->isModified());
		QCOMPARE(m_api->gen(), gen);
		QFile::setPermissions(dir.filePath("locked.mmp"), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
	}

	//! A missing plugin does not stop the load. It shows no message box and
	//! the reply gives it in 'load_errors'.
	void openProjectGivesMissingPluginInLoadErrors()
	{
		if (!hasInstruments()) { QSKIP("TripleOscillator cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmp");
		saveSongAndMakeAnother(file);
		editSavedSong(file, [](QDomDocument& doc) {
			auto instrument = doc.elementsByTagName("instrument").at(0).toElement();
			instrument.setAttribute("name", "nosuchsynth");
			instrument.firstChildElement().setTagName("nosuchsynth");
		});

		const auto errors = ok("open_project", {{"path", file}})["load_errors"].toArray();
		QCOMPARE(errors.size(), 1);
		QVERIFY2(errors[0].toString().contains("nosuchsynth"), qPrintable(errors[0].toString()));
		QCOMPARE(trackNames(), (QStringList{"Bass", "Lead"}));
		QCOMPARE(Engine::getSong()->projectFileName(), file);
	}

	//! The warning about old LADSPA controls goes to 'load_errors', not to a message box
	void openProjectGivesLadspaWarningInLoadErrors()
	{
		if (!hasInstruments()) { QSKIP("TripleOscillator cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmp");
		saveSongAndMakeAnother(file);
		editSavedSong(file, [](QDomDocument& doc) {
			// The file version before the LADSPA check, so that the check runs
			doc.documentElement().setAttribute("version", 29);
			auto effect = doc.createElement("ladspacontrols");
			effect.setAttribute("ports", 1);
			effect.setAttribute("port00", 0.5);
			doc.documentElement().appendChild(doc.createElement("oldeffect")).appendChild(effect);
		});

		const auto errors = ok("open_project", {{"path", file}})["load_errors"].toArray();
		QCOMPARE(errors.size(), 1);
		QVERIFY2(errors[0].toString().contains("LADSPA"), qPrintable(errors[0].toString()));
		QCOMPARE(trackNames(), (QStringList{"Bass", "Lead"}));
	}

	//! A Macro with a ranged link and its MIDI input, and a tempo sync, stay
	//! after save_project and open_project
	void openProjectKeepsMacroLinksAndSync()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("macro.mmp");
		saveMacroSong(file);
		ok("add_controller", {{"name", "Wobble"}});
		ok("set_param", {{"knob", WobbleSpeed}, {"sync", 0.5}});
		ok("save_project");
		currentSong(dir.filePath("current.mmp"));

		ok("open_project", {{"path", file}});
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto controllers = ok("list_controllers")["controllers"].toArray();
		QCOMPARE(controllers.size(), 2);
		const auto macro = controllers[0].toObject();
		QCOMPARE(macro["kind"].toString(), QString("macro"));
		QCOMPARE(macro["name"].toString(), QString("Filter"));
		QCOMPARE(macro["knobs"].toObject(), (QJsonObject{{"Value", 0.75}}));
		QCOMPARE(macro["midi"].toObject(), (QJsonObject{{"cc", 48}, {"channel", 1}, {"inputs", QJsonArray{apc}},
			{"missing", QJsonArray{}}}));
		const auto targets = macro["targets"].toArray();
		QCOMPARE(targets.size(), 1);
		QCOMPARE(targets[0].toObject()["min"].toInt(), 40);
		QCOMPARE(targets[0].toObject()["max"].toInt(), 120);
		QCOMPARE(listedKnob(WobbleSpeed)["sync"].toDouble(), 0.5);

		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);
		// After a load the pickup is armed: the knob must pass the value 0.75 first
		sendCc(apc, 1, 48, 127);
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);
		sendCc(apc, 1, 48, 0);
		QCOMPARE(steadyValue(bass->volumeModel()), 40.f);
	}

	// -----------------------------------------------------------------------
	// Files
	// -----------------------------------------------------------------------

	void listPluginsNeedsFileAndFileTypes()
	{
		// needs_file is true when the plugin makes no sound until a file is loaded.
		// Every instrument plugin must be in this table, so a new plugin fails here.
		static const auto needsFile = QHash<QString, bool>{
			{"audiofileprocessor", true}, {"bitinvader", false}, {"carlapatchbay", false}, {"carlarack", false},
			{"freeboy", false}, {"gigplayer", true}, {"kicker", false}, {"lb302", false}, {"malletsstk", false},
			{"monstro", false}, {"nes", false}, {"opulenz", false}, {"organic", false}, {"patman", true},
			{"sf2player", true}, {"sfxr", false}, {"sid", false}, {"slicert", true}, {"tripleoscillator", false},
			{"vestige", true}, {"vibedstrings", false}, {"watsyn", false}, {"xpressive", false},
			{"zynaddsubfx", false},
		};
		const auto plugins = ok("list_plugins")["plugins"].toArray();
		if (plugins.isEmpty()) { QSKIP("No instrument plugin can load in this test executable"); }
		auto afpTypes = QJsonArray{};
		for (const auto& item : plugins)
		{
			const auto plugin = item.toObject();
			const auto name = plugin["name"].toString();
			QVERIFY2(needsFile.contains(name), qPrintable("Add this plugin to the needs_file table: " + name));
			QVERIFY2(plugin["needs_file"].toBool() == needsFile[name], qPrintable(name));
			if (name == "audiofileprocessor") { afpTypes = plugin["file_types"].toArray(); }
		}
		QVERIFY(afpTypes.contains("wav"));
		const auto slicert = findByName(plugins, "slicert");
		if (!slicert.isEmpty()) { QCOMPARE(slicert["file_types"].toArray(), afpTypes); }
		const auto vestige = findByName(plugins, "vestige");
		if (!vestige.isEmpty()) { QCOMPARE(vestige["file_types"].toArray(), QJsonArray{}); }
		const auto zyn = findByName(plugins, "zynaddsubfx");
		if (!zyn.isEmpty()) { QCOMPARE(zyn["file_types"].toArray(), QJsonArray{"xiz"}); }
	}

	void loadFileIntoAudioFileProcessor()
	{
		auto* track = addPluginTrack("audiofileprocessor");
		if (!track) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto wav = writeWav(dir.filePath("Kick One.wav"));
		Engine::projectJournal()->clearJournal();

		const auto result = ok("load_file", {{"track", "tracks/0"}, {"path", wav}});
		QCOMPARE(result["file"].toString(), PathUtil::toShortestRelative(wav));
		QCOMPARE(result["type"].toString(), QString("instrument"));
		QCOMPARE(result["index"].toInt(), 0);
		QCOMPARE(result["instrument"].toObject()["name"].toString(), QString("audiofileprocessor"));
		// AFP names the track after the file
		QCOMPARE(result["name"].toString(), track->name());
		QCOMPARE(storedFile(track), PathUtil::toShortestRelative(wav));

		// One undo step
		QCOMPARE(ok("undo"), QJsonObject{});
		QCOMPARE(fail("undo").data["reason"].toString(), QString("nothing_to_undo"));
	}

	void loadFileExtensionIgnoresCase()
	{
		if (!addPluginTrack("audiofileprocessor")) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto wav = writeWav(dir.filePath("LOUD.WAV"));
		ok("load_file", {{"track", "tracks/0"}, {"path", wav}});
	}

	void loadFileWithFactorySamplePrefix()
	{
		auto* track = addPluginTrack("audiofileprocessor");
		if (!track) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		const auto path = QString("factorysample:drums/kick01.ogg");
		if (!QFileInfo::exists(PathUtil::toAbsolute(path))) { QSKIP("The factory samples are not found"); }
		const auto result = ok("load_file", {{"track", "tracks/0"}, {"path", path}});
		QCOMPARE(result["file"].toString(), path);
		QCOMPARE(storedFile(track), path);
	}

	void loadFileFollowsSymlink()
	{
#ifdef LMMS_BUILD_WIN32
		QSKIP("Windows needs extra rights to make a symlink");
#else
		auto* track = addPluginTrack("audiofileprocessor");
		if (!track) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto wav = writeWav(dir.filePath("real.wav"));
		const auto link = dir.filePath("link.wav");
		QVERIFY(QFile::link(wav, link));
		ok("load_file", {{"track", "tracks/0"}, {"path", link}});
		QVERIFY(!storedFile(track).isEmpty());
#endif
	}

	void loadFileSameFileAgainTakesCheckpoint()
	{
		if (!addPluginTrack("audiofileprocessor")) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto wav = writeWav(dir.filePath("a.wav"));
		ok("load_file", {{"track", "tracks/0"}, {"path", wav}});
		Engine::projectJournal()->clearJournal();
		ok("load_file", {{"track", "tracks/0"}, {"path", wav}});
		QVERIFY(Engine::projectJournal()->canUndo());
	}

	void loadFileUndoRestoresOldFileAndKnobHandlesAreStale()
	{
		auto* track = addPluginTrack("audiofileprocessor");
		if (!track) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto first = writeWav(dir.filePath("first.wav"));
		const auto second = writeWav(dir.filePath("second.wav"), 882);
		ok("load_file", {{"track", "tracks/0"}, {"path", first}});

		const auto knobs = ok("list_params", {{"target", "tracks/0"}})["groups"].toArray();
		auto knobHandle = QString{};
		auto knobPath = QString{};
		for (const auto& group : knobs)
		{
			for (const auto& knob : ok("list_params", {{"target", group.toObject()["path"]}})["knobs"].toArray())
			{
				if (knob.toObject()["name"].toString() == "Amplify")
				{
					knobHandle = knob.toObject()["handle"].toString();
					knobPath = knob.toObject()["path"].toString();
				}
			}
		}
		QVERIFY2(!knobHandle.isEmpty(), "AFP has no Amplify knob");
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		ok("set_automation_targets", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{knobPath}}});

		Engine::projectJournal()->clearJournal();
		ok("load_file", {{"track", "tracks/0"}, {"path", second}});
		QCOMPARE(storedFile(track), PathUtil::toShortestRelative(second));
		QCOMPARE(ok("undo"), QJsonObject{});
		QCOMPARE(storedFile(track), PathUtil::toShortestRelative(first));

		// The instrument was loaded again from its saved settings: the knob is a new object
		const auto error = fail("list_params", {{"target", knobHandle}});
		QCOMPARE(error.code, int{ControlError::NotFound});
		qInfo() << "A knob handle after undo of a load gives" << error.data["reason"].toString();
		ok("list_params", {{"target", knobPath}});
		// The automation is linked to the new knob
		QCOMPARE(clip->objects().size(), std::size_t{1});
	}

	void loadFileIntoSlicerT()
	{
		auto* track = addPluginTrack("slicert");
		if (!track) { QSKIP("SlicerT did not load"); }
		QTemporaryDir dir;
		const auto wav = writeWav(dir.filePath("loop.wav"), 44100);
		Engine::projectJournal()->clearJournal();
		const auto result = ok("load_file", {{"track", "tracks/0"}, {"path", wav}});
		QCOMPARE(result["file"].toString(), PathUtil::toShortestRelative(wav));
		QCOMPARE(storedFile(track), PathUtil::toShortestRelative(wav));
		// SlicerT sets "Original bpm" during the load: still one undo step
		QCOMPARE(ok("undo"), QJsonObject{});
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void loadFileIntoOpulenZIsOneUndoStep()
	{
		auto* track = addPluginTrack("opulenz");
		if (!track) { QSKIP("OpulenZ did not load"); }
		// An SBI file: signature, 32-byte name, 16 bytes of operator settings
		auto sbi = QByteArray("SBI\x1a");
		sbi.append(QByteArray("Test organ").leftJustified(32, '\0'));
		for (int i = 0; i < 16; ++i) { sbi.append(char(0x21 + i * 7)); }
		QTemporaryDir dir;
		const auto path = dir.filePath("organ.sbi");
		writeFile(path, sbi);
		Engine::projectJournal()->clearJournal();

		const auto result = ok("load_file", {{"track", "tracks/0"}, {"path", path}});
		QVERIFY(result["file"].isNull());
		// OpulenZ sets its operator knobs during the load: still one undo step
		QCOMPARE(ok("undo"), QJsonObject{});
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void loadFilePathErrors()
	{
		if (!addPluginTrack("audiofileprocessor")) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		QTemporaryDir dir;
		Engine::projectJournal()->clearJournal();

		const auto check = [this](const QString& path, const char* reason) {
			const auto error = fail("load_file", {{"track", "tracks/0"}, {"path", path}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["param"].toString(), QString("path"));
			QCOMPARE(error.data["reason"].toString(), QString(reason));
		};
		check("drums/kick01.ogg", "not_absolute");
		check(dir.filePath("missing.wav"), "file_not_found");
		check("factorysample:no/such/file.wav", "file_not_found");
		QDir(dir.path()).mkdir("folder.wav");
		check(dir.filePath("folder.wav"), "not_a_file");
		// A failed check changes nothing and takes no checkpoint
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void loadFileBadWav()
	{
		auto* track = addPluginTrack("audiofileprocessor");
		if (!track) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto good = writeWav(dir.filePath("good.wav"));
		ok("load_file", {{"track", "tracks/0"}, {"path", good}});
		const auto bad = dir.filePath("bad.wav");
		writeFile(bad, "RIFF0000WAVEthis is not audio");
		Engine::projectJournal()->clearJournal();

		const auto error = fail("load_file", {{"track", "tracks/0"}, {"path", bad}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("bad_file"));
		QCOMPARE(error.data["param"].toString(), QString("path"));
		QCOMPARE(storedFile(track), PathUtil::toShortestRelative(good));
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void loadFileFakeSoundFont()
	{
		auto* track = addPluginTrack("sf2player");
		if (!track) { QSKIP("Sf2 Player did not load"); }
		QTemporaryDir dir;
		const auto fake = dir.filePath("fake.sf2");
		writeFile(fake, "RIFF0000WAVEnot a soundfont");
		Engine::projectJournal()->clearJournal();
		const auto error = fail("load_file", {{"track", "tracks/0"}, {"path", fake}});
		QCOMPARE(error.data["reason"].toString(), QString("bad_file"));
		QVERIFY(storedFile(track).isEmpty());
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void loadFileSignatureChecks()
	{
		QTemporaryDir dir;
		const auto check = [&](const QString& plugin, const QString& file, const QByteArray& content) {
			Engine::getSong()->clearProject();
			if (!addPluginTrack(plugin)) { qWarning() << plugin << "did not load, skipped"; return; }
			const auto path = dir.filePath(file);
			writeFile(path, content);
			const auto error = fail("load_file", {{"track", "tracks/0"}, {"path", path}});
			QVERIFY2(error.data["reason"].toString() == "bad_file", qPrintable(plugin));
		};
		check("gigplayer", "fake.gig", "RIFF0000sfbk");
		check("patman", "fake.pat", "GF2PATCH110");
		check("opulenz", "fake.sbi", "SBX\x1a");
		check("zynaddsubfx", "empty.xiz", "");
	}

	void loadFileUnsupportedType()
	{
		if (!addPluginTrack("audiofileprocessor")) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		QTemporaryDir dir;
		const auto sf2 = dir.filePath("font.sf2");
		writeFile(sf2, "RIFF0000sfbk");
		const auto error = fail("load_file", {{"track", "tracks/0"}, {"path", sf2}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["param"].toString(), QString("path"));
		QCOMPARE(error.data["reason"].toString(), QString("unsupported_file_type"));
		QVERIFY(error.data["valid"].toArray().contains("wav"));
		QCOMPARE(error.data["plugins"].toArray(), QJsonArray{"sf2player"});
	}

	void loadFileNoFileSupport()
	{
		if (!hasTripleOscillator(addInstrumentTrack("Lead"))) { QSKIP("TripleOscillator cannot load"); }
		QTemporaryDir dir;
		const auto wav = writeWav(dir.filePath("a.wav"));
		const auto error = fail("load_file", {{"track", "tracks/0"}, {"path", wav}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["param"].toString(), QString("track"));
		QCOMPARE(error.data["reason"].toString(), QString("no_file_support"));
	}

	void loadFileWrongTrackType()
	{
		Track::create(Track::Type::Sample, Engine::getSong());
		QTemporaryDir dir;
		const auto wav = writeWav(dir.filePath("a.wav"));
		const auto error = fail("load_file", {{"track", "tracks/0"}, {"path", wav}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_track_type"));
	}

	void findFilesInUserFolders()
	{
		// find_files gives only the file types of the plugins that load
		if (ok("list_plugins")["plugins"].toArray().isEmpty())
		{
			QSKIP("No instrument plugin can load in this test executable");
		}
		QTemporaryDir dir;
		const auto oldWorkingDir = ConfigManager::inst()->workingDir();
		ConfigManager::inst()->setWorkingDir(dir.path());
		const auto restore = qScopeGuard([&] { ConfigManager::inst()->setWorkingDir(oldWorkingDir); });

		const auto kick = writeWav(dir.filePath("samples/zzq drums/zzqkick.wav"));
		writeWav(dir.filePath("samples/zzq drums/zzqsnare.wav"));
		writeFile(dir.filePath("samples/zzq drums/zzqnotes.txt"), "text");
		writeFile(dir.filePath("samples/soundfonts/zzqpiano.sf2"), "RIFF0000sfbk");
		writeFile(dir.filePath("presets/zzqbass.xiz"), "<xml/>");
		writeFile(dir.filePath("presets/zzqbass.xpf"), "<xml/>");

		// All words must match, case ignored
		auto result = ok("find_files", {{"query", "ZZQ kick"}});
		auto files = result["files"].toArray();
		QCOMPARE(files.size(), 1);
		const auto file = files[0].toObject();
		QCOMPARE(file["path"].toString(), QString("usersample:zzq drums/zzqkick.wav"));
		QCOMPARE(QFileInfo(file["absolute"].toString()).canonicalFilePath(), QFileInfo(kick).canonicalFilePath());
		QCOMPARE(file["size"].toInt(), static_cast<int>(QFileInfo(kick).size()));
		QCOMPARE(result["total"].toInt(), 1);
		QCOMPARE(result["truncated"].toBool(), false);

		// Default: only files that an in-scope plugin loads; each file once, sorted
		result = ok("find_files", {{"query", "zzq"}});
		auto paths = QStringList{};
		for (const auto& f : result["files"].toArray()) { paths << f.toObject()["path"].toString(); }
		QCOMPARE(paths.size(), 4);
		QVERIFY(paths.contains("usersample:zzq drums/zzqsnare.wav"));
		QVERIFY(paths.contains("preset:zzqbass.xiz"));
		auto sorted = paths;
		sorted.sort();
		QCOMPARE(paths, sorted);
		for (const auto& path : paths) { QVERIFY2(!path.endsWith(".txt") && !path.endsWith(".xpf"), qPrintable(path)); }

		// A path is ready for load_file
		for (const auto& f : result["files"].toArray())
		{
			const auto entry = f.toObject();
			QCOMPARE(QFileInfo(PathUtil::toAbsolute(entry["path"].toString())).canonicalFilePath(),
				QFileInfo(entry["absolute"].toString()).canonicalFilePath());
		}

		// Filter by plugin or by extensions
		result = ok("find_files", {{"query", "zzq"}, {"plugin", "sf2player"}});
		QCOMPARE(result["files"].toArray().size(), 1);
		QVERIFY(result["files"].toArray()[0].toObject()["path"].toString().endsWith("zzqpiano.sf2"));
		result = ok("find_files", {{"query", "zzq"}, {"extensions", QJsonArray{".TXT", "xpf"}}});
		QCOMPARE(result["files"].toArray().size(), 2);

		// Limit
		result = ok("find_files", {{"query", "zzq"}, {"limit", 1}});
		QCOMPARE(result["files"].toArray().size(), 1);
		QCOMPARE(result["total"].toInt(), 4);
		QCOMPARE(result["truncated"].toBool(), true);

		// load_file takes a found path
		if (!addPluginTrack("audiofileprocessor")) { QSKIP("AudioFileProcessor cannot load in this test executable"); }
		const auto loaded = ok("load_file", {{"track", "tracks/0"}, {"path", "usersample:zzq drums/zzqkick.wav"}});
		QCOMPARE(loaded["file"].toString(), QString("usersample:zzq drums/zzqkick.wav"));
	}

	void findFilesFindsFactorySamples()
	{
		// find_files gives only the file types of the plugins that load
		if (ok("list_plugins")["plugins"].toArray().isEmpty())
		{
			QSKIP("No instrument plugin can load in this test executable");
		}
		if (!QFileInfo::exists(PathUtil::toAbsolute("factorysample:drums/kick01.ogg")))
		{
			QSKIP("The factory samples are not found");
		}
		const auto result = ok("find_files", {{"query", "drums/kick01"}});
		auto found = false;
		for (const auto& f : result["files"].toArray())
		{
			if (f.toObject()["path"].toString() == "factorysample:drums/kick01.ogg") { found = true; }
		}
		QVERIFY(found);
		QVERIFY(ok("find_files")["files"].toArray().size() <= 50);
	}

	void findFilesBadParams()
	{
		const auto check = [this](const QJsonObject& params, const char* param, const char* reason) {
			const auto error = fail("find_files", params);
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["param"].toString(), QString(param));
			QCOMPARE(error.data["reason"].toString(), QString(reason));
		};
		check({{"plugin", "sf2player"}, {"extensions", QJsonArray{"sf2"}}}, "extensions", "conflicting_params");
		check({{"plugin", "tripleoscillator"}}, "plugin", "unknown_plugin");
		check({{"limit", 0}}, "limit", "out_of_range");
		check({{"limit", 501}}, "limit", "out_of_range");
		check({{"limit", 2.5}}, "limit", "not_whole");
		check({{"extensions", QJsonArray{1}}}, "extensions", "bad_value");
		check({{"extensions", QJsonArray{}}}, "extensions", "bad_value");
		QVERIFY(fail("find_files", {{"plugin", "nope"}}).data["valid"].toArray().contains("audiofileprocessor"));
	}

	// -----------------------------------------------------------------------
	// Pattern Editor
	// -----------------------------------------------------------------------

	//! Adds a pattern track to the Song Editor
	PatternTrack* addPatternTrack(const QString& name)
	{
		auto* track = dynamic_cast<PatternTrack*>(Track::create(Track::Type::Pattern, Engine::getSong()));
		track->setName(name);
		return track;
	}

	//! Adds an instrument row to the Pattern Editor. It has one clip for each pattern.
	Track* addPatternRow(const QString& name)
	{
		auto* row = Track::create(Track::Type::Instrument, Engine::patternStore());
		row->setName(name);
		return row;
	}

	static MidiClip* cell(Track* row, int pattern)
	{
		return dynamic_cast<MidiClip*>(row->getClip(pattern));
	}

	void patternEditorPathsAndHandles()
	{
		addInstrumentTrack("Bass");
		addPatternTrack("Beat");
		addPatternTrack("Fill");
		addPatternRow("Kick");
		addPatternRow("Snare");

		// list_tracks gives the Song Editor tracks only
		const auto tracks = ok("list_tracks")["tracks"].toArray();
		QCOMPARE(tracks.size(), 3);
		QCOMPARE(tracks[1].toObject()["container"].toString(), QString("song"));
		QCOMPARE(tracks[1].toObject()["pattern"].toInt(), 0);
		QCOMPARE(tracks[2].toObject()["pattern"].toInt(), 1);
		QVERIFY(!tracks[0].toObject().contains("pattern"));

		// A row by name, index and handle
		auto row = ok("list_tracks", {{"track", "pattern_editor/\"Snare\""}})["tracks"].toArray();
		QCOMPARE(row.size(), 1);
		const auto entry = row[0].toObject();
		QCOMPARE(entry["path"].toString(), QString("pattern_editor/\"Snare\""));
		QCOMPARE(entry["index"].toInt(), 1);
		QCOMPARE(entry["container"].toString(), QString("pattern_editor"));
		QCOMPARE(entry["clip_count"].toInt(), 2);
		QCOMPARE(ok("list_tracks", {{"track", "pattern_editor/1"}})["tracks"].toArray()[0].toObject()["handle"],
			entry["handle"]);
		QCOMPARE(ok("list_tracks", {{"track", entry["handle"]}})["tracks"].toArray()[0].toObject()["path"],
			entry["path"]);

		// The clips of a row are in pattern order, and a clip handle resolves
		const auto clips = ok("list_clips", {{"track", "pattern_editor/\"Kick\""}})["clips"].toArray();
		QCOMPARE(clips.size(), 2);
		const auto second = clips[1].toObject();
		QCOMPARE(second["path"].toString(), QString("pattern_editor/\"Kick\"/clips/1"));
		QCOMPARE(second["pattern"].toInt(), 1);
		QCOMPARE(second["steps"].toInt(), 16);
		QCOMPARE(second["beat"].toBool(), true);
		QCOMPARE(ok("get_notes", {{"clip", second["handle"]}})["clip"].toObject()["path"], second["path"]);

		// Knobs of a row
		QVERIFY(!ok("list_params", {{"target", "pattern_editor/\"Kick\""}})["knobs"].toArray().isEmpty());

		auto error = fail("list_clips", {{"track", "pattern_editor/\"Hat\""}});
		QCOMPARE(error.data["reason"].toString(), QString("path_not_found"));
		QCOMPARE(error.data["names"].toArray(), (QJsonArray{"Kick", "Snare"}));
		error = fail("get_notes", {{"clip", "pattern_editor/\"Kick\"/clips/2"}});
		QCOMPARE(error.data["reason"].toString(), QString("path_not_found"));
		error = fail("list_tracks", {{"track", "tracks/\"Kick\""}});
		QCOMPARE(error.data["reason"].toString(), QString("path_not_found"));
	}

	void addPatternTrackAddsAPattern()
	{
		auto* row = addPatternRow("Kick");
		QCOMPARE(row->numOfClips(), 1); // LMMS adds a pattern for the first row

		const auto track = ok("add_pattern_track", {{"name", "Chorus"}});
		QCOMPARE(track["type"].toString(), QString("pattern"));
		QCOMPARE(track["name"].toString(), QString("Chorus"));
		QCOMPARE(track["pattern"].toInt(), 1);
		QCOMPARE(track["index"].toInt(), 1);
		QCOMPARE(track["path"].toString(), QString("tracks/\"Chorus\""));
		QCOMPARE(row->numOfClips(), 2);

		QCOMPARE(ok("add_pattern_track")["name"].toString(), QString("Pattern 2"));
		QCOMPARE(fail("add_pattern_track", {{"name", " "}}).data["reason"].toString(), QString("bad_value"));
		QCOMPARE(row->numOfClips(), 3);
	}

	void addInstrumentTrackToPatternEditor()
	{
		if (!hasTripleOscillator(addInstrumentTrack("Probe")))
		{
			QSKIP("TripleOscillator cannot load in this test executable");
		}
		const auto row = ok("add_instrument_track", {{"plugin", "tripleoscillator"}, {"name", "Kick"},
			{"container", "pattern_editor"}});
		QCOMPARE(row["path"].toString(), QString("pattern_editor/\"Kick\""));
		QCOMPARE(row["container"].toString(), QString("pattern_editor"));
		QCOMPARE(row["index"].toInt(), 0);
		QCOMPARE(Engine::patternStore()->tracks().size(), std::size_t{1});

		// There was no pattern, so LMMS added a pattern track
		QCOMPARE(row["clip_count"].toInt(), 1);
		const auto tracks = ok("list_tracks")["tracks"].toArray();
		QCOMPARE(tracks.size(), 2);
		QCOMPARE(tracks[1].toObject()["type"].toString(), QString("pattern"));

		const auto error = fail("add_instrument_track", {{"plugin", "tripleoscillator"}, {"container", "piano"}});
		QCOMPARE(error.data["reason"].toString(), QString("unknown_option"));
		QCOMPARE(error.data["param"].toString(), QString("container"));
		QCOMPARE(Engine::getSong()->tracks().size(), std::size_t{2});
	}

	void addPatternClip()
	{
		addPatternTrack("Beat");
		cell(addPatternRow("Kick"), 0)->addSteps(); // The pattern is 2 bars long
		Engine::projectJournal()->clearJournal();

		const auto clip = ok("add_pattern_clip", {{"track", "tracks/\"Beat\""}, {"start", 768}});
		QCOMPARE(clip["kind"].toString(), QString("pattern"));
		QCOMPARE(clip["pattern"].toInt(), 0);
		QCOMPARE(clip["start"].toInt(), 768);
		QCOMPARE(clip["length"].toInt(), 384);
		QCOMPARE(clip["path"].toString(), QString("tracks/\"Beat\"/clips/0"));
		QVERIFY(Engine::getSong()->isModified());

		QCOMPARE(ok("add_pattern_clip", {{"track", "tracks/0"}, {"start", 0}, {"length", 96}})["length"].toInt(), 96);

		// Each call is one undo step
		Engine::projectJournal()->undo();
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(Engine::getSong()->tracks().front()->numOfClips(), 0);
	}

	void addClipToTheWrongTrack()
	{
		addInstrumentTrack("Bass");
		addPatternTrack("Beat");
		addPatternRow("Kick");

		auto error = fail("add_pattern_clip", {{"track", "tracks/\"Bass\""}, {"start", 0}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_track_type"));
		QCOMPARE(error.data["type"].toString(), QString("instrument"));
		error = fail("add_midi_clip", {{"track", "tracks/\"Beat\""}, {"start", 0}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_track_type"));
		error = fail("add_midi_clip", {{"track", "pattern_editor/0"}, {"start", 0}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("fixed_clip"));
		QCOMPARE(Engine::patternStore()->tracks().front()->numOfClips(), 1);
	}

	void listPatterns()
	{
		addPatternTrack("Beat");
		addPatternTrack("Fill");
		auto* kick = addPatternRow("Kick");
		addPatternRow("Snare");
		cell(kick, 1)->setStep(0, true);
		cell(kick, 1)->setStep(4, true);
		cell(kick, 1)->addSteps();

		const auto result = ok("list_patterns");
		const auto patterns = result["patterns"].toArray();
		QCOMPARE(patterns.size(), 2);
		const auto fill = patterns[1].toObject();
		QCOMPARE(fill["index"].toInt(), 1);
		QCOMPARE(fill["name"].toString(), QString("Fill"));
		QCOMPARE(fill["track"].toObject()["path"].toString(), QString("tracks/\"Fill\""));
		QCOMPARE(fill["length"].toInt(), 384);
		QCOMPARE(fill["steps"].toInt(), 32);
		QCOMPARE(patterns[0].toObject()["steps"].toInt(), 16);

		const auto rows = result["rows"].toArray();
		QCOMPARE(rows.size(), 2);
		const auto row = rows[0].toObject();
		QCOMPARE(row["path"].toString(), QString("pattern_editor/\"Kick\""));
		QCOMPARE(row["type"].toString(), QString("instrument"));
		const auto clips = row["clips"].toArray();
		QCOMPARE(clips.size(), 2);
		QCOMPARE(clips[1].toObject()["on"].toArray(), (QJsonArray{0, 4}));
		QCOMPARE(clips[1].toObject()["steps"].toInt(), 32);
		QCOMPARE(clips[1].toObject()["pattern"].toInt(), 1);
		QCOMPARE(clips[0].toObject()["on"].toArray(), QJsonArray{});

		// One pattern, by number or by its track
		for (const auto& pattern : {QJsonValue{1}, QJsonValue{"tracks/\"Fill\""}})
		{
			const auto one = ok("list_patterns", {{"pattern", pattern}});
			QCOMPARE(one["patterns"].toArray().size(), 1);
			const auto cells = one["rows"].toArray()[0].toObject()["clips"].toArray();
			QCOMPARE(cells.size(), 1);
			QCOMPARE(cells[0].toObject()["pattern"].toInt(), 1);
		}
		QCOMPARE(fail("list_patterns", {{"pattern", 2}}).data["reason"].toString(), QString("bad_value"));
		QCOMPARE(fail("list_patterns", {{"pattern", "pattern_editor/0"}}).data["reason"].toString(),
			QString("wrong_track_type"));
	}

	void listPatternsOfEmptyProject()
	{
		const auto result = ok("list_patterns");
		QCOMPARE(result["patterns"].toArray(), QJsonArray{});
		QCOMPARE(result["rows"].toArray(), QJsonArray{});
	}

	void setStepsOnAndOff()
	{
		addPatternTrack("Beat");
		auto* clip = cell(addPatternRow("Kick"), 0);
		clip->setStep(2, true);
		Engine::projectJournal()->clearJournal();

		const auto result = ok("set_steps", {{"clip", "pattern_editor/\"Kick\"/clips/0"},
			{"on", QJsonArray{0, 4, QJsonObject{{"step", 8}, {"volume", 60}, {"key", 64}, {"pan", -20}}}},
			{"off", QJsonArray{2, 3}}});
		QCOMPARE(result["on"].toArray(), (QJsonArray{0, 4, 8}));
		QCOMPARE(result["beat"].toBool(), true);
		QCOMPARE(result["steps"].toInt(), 16);
		QVERIFY(Engine::getSong()->isModified());
		QCOMPARE(clip->notes().size(), std::size_t{3});
		for (const auto* note : clip->notes()) { QCOMPARE(note->type(), Note::Type::Step); }
		const auto* eight = clip->noteAtStep(8);
		QCOMPARE(eight->key(), 64);
		QCOMPARE(eight->getVolume(), volume_t{60});
		QCOMPARE(eight->getPanning(), panning_t{-20});
		QCOMPARE(eight->pos().getTicks(), 96);
		QCOMPARE(clip->noteAtStep(0)->key(), DefaultKey);

		const auto notes = ok("get_notes", {{"clip", "pattern_editor/0/clips/0"}})["notes"].toArray();
		QCOMPARE(notes.size(), 3);
		QCOMPARE(notes[2].toObject()["step"].toBool(), true);

		// One undo step
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->notes().size(), std::size_t{1});
		QVERIFY(clip->noteAtStep(2));
	}

	void setStepsChangesOneStepAndKeepsTheOthers()
	{
		addPatternTrack("Beat");
		auto* clip = cell(addPatternRow("Kick"), 0);
		ok("set_steps", {{"clip", "pattern_editor/0/clips/0"},
			{"on", QJsonArray{QJsonObject{{"step", 4}, {"key", 50}}, 6}}});
		Engine::projectJournal()->clearJournal();

		// A step that is on gets new values; the values not given stay
		ok("set_steps", {{"clip", "pattern_editor/0/clips/0"}, {"on", QJsonArray{QJsonObject{{"step", 4}, {"volume", 150}}}}});
		QCOMPARE(clip->notes().size(), std::size_t{2});
		QCOMPARE(clip->noteAtStep(4)->key(), 50);
		QCOMPARE(clip->noteAtStep(4)->getVolume(), volume_t{150});

		// No change: no checkpoint
		Engine::projectJournal()->clearJournal();
		ok("set_steps", {{"clip", "pattern_editor/0/clips/0"}, {"on", QJsonArray{6, QJsonObject{{"step", 4}, {"key", 50}}}},
			{"off", QJsonArray{0}}, {"steps", 16}});
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setStepsChangesTheStepCount()
	{
		addPatternTrack("Beat");
		auto* kick = addPatternRow("Kick");
		auto* clip = cell(kick, 0);
		Engine::projectJournal()->clearJournal();

		auto result = ok("set_steps", {{"clip", "pattern_editor/0/clips/0"}, {"steps", 48}, {"on", QJsonArray{40}}});
		QCOMPARE(result["steps"].toInt(), 48);
		QCOMPARE(result["length"].toInt(), 576);
		QCOMPARE(result["on"].toArray(), QJsonArray{40});
		QCOMPARE(ok("list_patterns")["patterns"].toArray()[0].toObject()["length"].toInt(), 576);

		// Fewer steps removes the steps after the end
		result = ok("set_steps", {{"clip", "pattern_editor/0/clips/0"}, {"steps", 16}});
		QCOMPARE(result["steps"].toInt(), 16);
		QCOMPARE(result["on"].toArray(), QJsonArray{});
		QVERIFY(clip->notes().empty());

		Engine::projectJournal()->undo();
		QCOMPARE(clip->steps(), 48);
		QVERIFY(clip->noteAtStep(40));
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->steps(), 16);
	}

	void setStepsErrorsChangeNothing_data()
	{
		QTest::addColumn<QJsonObject>("params");
		QTest::addColumn<QString>("param");
		QTest::addColumn<QString>("reason");
		QTest::newRow("no params") << QJsonObject{} << "" << "no_params";
		QTest::newRow("step too big") << QJsonObject{{"on", QJsonArray{0, 32}}} << "on" << "bad_step";
		QTest::newRow("negative step") << QJsonObject{{"off", QJsonArray{-1}}} << "off" << "bad_step";
		QTest::newRow("step not whole") << QJsonObject{{"on", QJsonArray{1.5}}} << "on" << "bad_step";
		QTest::newRow("no step field") << QJsonObject{{"on", QJsonArray{QJsonObject{{"key", 60}}}}} << "on"
			<< "bad_step";
		QTest::newRow("unknown field") << QJsonObject{{"on", QJsonArray{QJsonObject{{"step", 0}, {"length", 6}}}}}
			<< "on" << "bad_step";
		QTest::newRow("bad volume") << QJsonObject{{"on", QJsonArray{0, QJsonObject{{"step", 1}, {"volume", 201}}}}}
			<< "on" << "bad_step";
		QTest::newRow("on and off") << QJsonObject{{"on", QJsonArray{0, 3}}, {"off", QJsonArray{3}}} << "off"
			<< "conflicting_params";
		QTest::newRow("steps not a multiple") << QJsonObject{{"steps", 24}} << "steps" << "bad_value";
		QTest::newRow("steps too small") << QJsonObject{{"steps", 0}} << "steps" << "";
		QTest::newRow("step after new count") << QJsonObject{{"steps", 16}, {"on", QJsonArray{20}}} << "on"
			<< "bad_step";
	}

	void setStepsErrorsChangeNothing()
	{
		QFETCH(QJsonObject, params);
		QFETCH(QString, param);
		QFETCH(QString, reason);
		addPatternTrack("Beat");
		auto* clip = cell(addPatternRow("Kick"), 0);
		clip->addSteps();
		clip->setStep(20, true);
		Engine::projectJournal()->clearJournal();

		params["clip"] = "pattern_editor/0/clips/0";
		const auto error = fail("set_steps", params);
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["param"].toString(), param);
		QCOMPARE(error.data["reason"].toString(), reason);
		QCOMPARE(clip->steps(), 32);
		QCOMPARE(clip->notes().size(), std::size_t{1});
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setStepsNeedsAPatternEditorClip()
	{
		addMidiClip(addInstrumentTrack("Bass"), 0);
		const auto error = fail("set_steps", {{"clip", "tracks/0/clips/0"}, {"on", QJsonArray{0}}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_clip_kind"));
		QVERIFY(dynamic_cast<MidiClip*>(Engine::getSong()->tracks().front()->getClip(0))->notes().empty());
	}

	void setNotesKeepsStepNotes()
	{
		addPatternTrack("Beat");
		auto* clip = cell(addPatternRow("Kick"), 0);
		clip->setStep(0, true);
		clip->setStep(8, true);

		// get_notes, then set_notes with the same notes keeps a beat clip
		auto notes = ok("get_notes", {{"clip", "pattern_editor/0/clips/0"}})["notes"].toArray();
		auto replace = QJsonArray{};
		for (const auto& note : notes)
		{
			auto object = note.toObject();
			object["volume"] = 120;
			replace.append(object);
		}
		ok("set_notes", {{"clip", "pattern_editor/0/clips/0"}, {"replace", replace}});
		QCOMPARE(clip->type(), MidiClip::Type::BeatClip);
		QCOMPARE(clip->noteAtStep(8)->getVolume(), volume_t{120});

		// A regular note makes it a melody clip
		const auto result = ok("set_notes", {{"clip", "pattern_editor/0/clips/0"}, {"add", QJsonArray{
			QJsonObject{{"start", 24}, {"length", 48}, {"key", 60}}}}});
		QCOMPARE(clip->type(), MidiClip::Type::MelodyClip);
		QCOMPARE(ok("list_clips", {{"track", "pattern_editor/0"}})["clips"].toArray()[0].toObject()["beat"].toBool(),
			false);
		Q_UNUSED(result);

		const auto error = fail("set_notes", {{"clip", "pattern_editor/0/clips/0"}, {"add", QJsonArray{
			QJsonObject{{"start", 0}, {"length", 12}, {"key", 61}, {"step", 1}}}}});
		QCOMPARE(error.data["reason"].toString(), QString("bad_note"));
	}

	void patternEditorClipsAreFixed()
	{
		addPatternTrack("Beat");
		auto* clip = addPatternRow("Kick")->getClip(0);
		Engine::projectJournal()->clearJournal();

		for (const auto& [param, value] : std::vector<std::pair<QString, QJsonValue>>{{"start", 192}, {"length", 96}})
		{
			const auto error = fail("edit_clip", {{"clip", "pattern_editor/0/clips/0"}, {param, value}, {"name", "x"}});
			QCOMPARE(error.code, int{ControlError::NotAllowed});
			QCOMPARE(error.data["reason"].toString(), QString("fixed_clip"));
			QCOMPARE(error.data["param"].toString(), param);
		}
		auto error = fail("remove_clip", {{"clip", "pattern_editor/0/clips/0"}});
		QCOMPARE(error.data["reason"].toString(), QString("fixed_clip"));
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->name(), QString());

		// A name and a mute are allowed
		const auto edited = ok("edit_clip", {{"clip", "pattern_editor/0/clips/0"}, {"name", "Verse"}, {"muted", true}});
		QCOMPARE(edited["name"].toString(), QString("Verse"));
		QVERIFY(clip->isMuted());
	}

	void removePatternEditorRow()
	{
		addPatternTrack("Beat");
		addPatternRow("Kick");
		auto* snare = addPatternRow("Snare");

		auto hooked = QList<Track*>{};
		m_api->setTrackViewRemover([&](Track* track) { hooked << track; });
		const auto removed = ok("remove_track", {{"track", "pattern_editor/\"Snare\""}})["removed"].toObject();
		m_api->setTrackViewRemover(nullptr);

		QCOMPARE(removed["path"].toString(), QString("pattern_editor/\"Snare\""));
		QCOMPARE(hooked, QList<Track*>{snare});
		QCOMPARE(Engine::patternStore()->tracks().size(), std::size_t{1});
		QCOMPARE(Engine::getSong()->tracks().size(), std::size_t{1});
	}

	void renamePatternEditorRow()
	{
		addPatternTrack("Beat");
		addPatternRow("Kick");
		const auto row = ok("rename_track", {{"track", "pattern_editor/0"}, {"name", "Kick 2"}});
		QCOMPARE(row["path"].toString(), QString("pattern_editor/\"Kick 2\""));
		QCOMPARE(row["index"].toInt(), 0);
	}

	// -----------------------------------------------------------------------
	// Automation
	// -----------------------------------------------------------------------

	Track* addAutomationTrack(const QString& name, TrackContainer* container = Engine::getSong())
	{
		auto* track = Track::create(Track::Type::Automation, container);
		track->setName(name);
		return track;
	}

	AutomationClip* addAutomationClip(Track* track, int start)
	{
		auto* clip = dynamic_cast<AutomationClip*>(track->createClip(TimePos{start}));
		clip->movePosition(TimePos{start});
		return clip;
	}

	//! A Song Editor automation clip with no points, linked to the volume of a track "Bass".
	//! The automation track is tracks/1 ("Auto").
	AutomationClip* volumeClip()
	{
		auto* bass = addInstrumentTrack("Bass");
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		clip->addObject(bass->volumeModel());
		clip->clear();
		return clip;
	}

	static QJsonObject point(int start, double value)
	{
		return {{"start", start}, {"value", value}};
	}

	void addAutomationTrack()
	{
		Engine::projectJournal()->clearJournal();
		const auto track = ok("add_automation_track", {{"name", "Pan"}});
		QCOMPARE(track["type"].toString(), QString("automation"));
		QCOMPARE(track["name"].toString(), QString("Pan"));
		QCOMPARE(track["path"].toString(), QString("tracks/\"Pan\""));
		QCOMPARE(track["index"].toInt(), 0);
		QCOMPARE(Engine::getSong()->tracks().size(), std::size_t{1});
		QCOMPARE(Engine::getSong()->tracks().front()->type(), Track::Type::Automation);
		QVERIFY(Engine::getSong()->isModified());

		// Cannot be undone, the same as in the GUI
		QVERIFY(!Engine::projectJournal()->canUndo());

		QVERIFY(ok("add_automation_track")["handle"].toString().startsWith(m_api->gen() + ":track:"));
		QCOMPARE(fail("add_automation_track", {{"name", "  "}}).data["reason"].toString(), QString("bad_value"));
		QCOMPARE(Engine::getSong()->tracks().size(), std::size_t{2});
	}

	void addAutomationTrackHold()
	{
		auto track = ok("add_automation_track", {{"name", "K1"}});
		QCOMPARE(track["hold"].toBool(), true);
		QVERIFY(dynamic_cast<AutomationTrack*>(Engine::getSong()->tracks().back())->holdAfterClipEnd());

		track = ok("add_automation_track", {{"name", "K2"}, {"hold", false}});
		QCOMPARE(track["hold"].toBool(), false);
		QVERIFY(!dynamic_cast<AutomationTrack*>(Engine::getSong()->tracks().back())->holdAfterClipEnd());

		// A bad value adds no track
		for (const auto& value : {QJsonValue{"no"}, QJsonValue{0}})
		{
			const auto error = fail("add_automation_track", {{"hold", value}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["param"].toString(), QString("hold"));
		}
		QCOMPARE(Engine::getSong()->tracks().size(), std::size_t{2});
	}

	void listTracksShowsHold()
	{
		addInstrumentTrack("Bass");
		auto* track = dynamic_cast<AutomationTrack*>(addAutomationTrack("K1"));
		track->setHoldAfterClipEnd(false);
		addAutomationTrack("K2");

		const auto tracks = ok("list_tracks")["tracks"].toArray();
		QVERIFY(!tracks[0].toObject().contains("hold"));
		QCOMPARE(tracks[1].toObject()["hold"], QJsonValue{false});
		QCOMPARE(tracks[2].toObject()["hold"], QJsonValue{true});
	}

	void editTrackHold()
	{
		auto* track = dynamic_cast<AutomationTrack*>(addAutomationTrack("K1"));
		QTemporaryDir dir;
		ok("save_project", {{"path", dir.filePath("song.mmp")}});
		Engine::projectJournal()->clearJournal();

		const auto entry = ok("edit_track", {{"track", "tracks/\"K1\""}, {"hold", false}});
		QCOMPARE(entry["hold"], QJsonValue{false});
		QCOMPARE(entry["path"].toString(), QString("tracks/\"K1\""));
		QVERIFY(!track->holdAfterClipEnd());
		QVERIFY(Engine::getSong()->isModified());

		// The same value is a no-op with no checkpoint
		ok("edit_track", {{"track", "tracks/0"}, {"hold", false}});

		// One undo step
		Engine::projectJournal()->undo();
		QVERIFY(track->holdAfterClipEnd());
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void editTrackBadParams()
	{
		addInstrumentTrack("Bass");
		addAutomationTrack("K1");
		Engine::projectJournal()->clearJournal();

		auto error = fail("edit_track", {{"track", "tracks/1"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("no_params"));

		for (const auto& value : {QJsonValue{"no"}, QJsonValue{1}})
		{
			error = fail("edit_track", {{"track", "tracks/1"}, {"hold", value}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["param"].toString(), QString("hold"));
		}

		error = fail("edit_track", {{"track", "tracks/0"}, {"hold", false}});
		QCOMPARE(error.data["param"].toString(), QString("track"));
		QCOMPARE(error.data["reason"].toString(), QString("wrong_track_type"));

		error = fail("edit_track", {{"track", "tracks/1"}, {"color", "red"}});
		QCOMPARE(error.data["param"].toString(), QString("color"));

		QVERIFY(dynamic_cast<AutomationTrack*>(Engine::getSong()->tracks().back())->holdAfterClipEnd());
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void editTrackRejectsAPatternEditorRow()
	{
		addAutomationTrack("Row", Engine::patternStore());
		const auto error = fail("edit_track", {{"track", "pattern_editor/\"Row\""}, {"hold", false}});
		QCOMPARE(error.data["param"].toString(), QString("track"));
	}

	void addAutomationClip()
	{
		addAutomationTrack("Auto");
		Engine::projectJournal()->clearJournal();

		// With no length, the clip resizes with its points
		auto clip = ok("add_automation_clip", {{"track", "tracks/\"Auto\""}, {"start", 384}});
		QCOMPARE(clip["kind"].toString(), QString("automation"));
		QCOMPARE(clip["start"].toInt(), 384);
		QCOMPARE(clip["length"].toInt(), 192);
		QCOMPARE(clip["path"].toString(), QString("tracks/\"Auto\"/clips/0"));
		QVERIFY(Engine::getSong()->isModified());

		clip = ok("add_automation_clip", {{"track", "tracks/0"}, {"start", 0}, {"length", 6144}});
		QCOMPARE(clip["length"].toInt(), 6144);
		QCOMPARE(clip["index"].toInt(), 0);

		// Each call is one undo step
		Engine::projectJournal()->undo();
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(Engine::getSong()->tracks().front()->numOfClips(), 0);
	}

	void addAutomationClipBadParams()
	{
		addInstrumentTrack("Bass");
		addAutomationTrack("Auto");
		addAutomationTrack("Row", Engine::patternStore());
		Engine::projectJournal()->clearJournal();

		auto error = fail("add_automation_clip", {{"track", "tracks/\"Bass\""}, {"start", 0}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_track_type"));
		QCOMPARE(error.data["type"].toString(), QString("instrument"));
		error = fail("add_automation_clip", {{"track", "tracks/\"Auto\""}, {"start", -1}});
		QCOMPARE(error.data["param"].toString(), QString("start"));
		error = fail("add_automation_clip", {{"track", "tracks/\"Auto\""}, {"start", 0}, {"length", 0}});
		QCOMPARE(error.data["param"].toString(), QString("length"));
		error = fail("add_automation_clip", {{"track", "pattern_editor/\"Row\""}, {"start", 0}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("fixed_clip"));
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(Engine::getSong()->tracks().back()->numOfClips(), 0);
	}

	void getAutomation()
	{
		auto* clip = volumeClip();
		clip->putValue(TimePos{0}, 100, false);
		clip->putValues(TimePos{96}, 50, 150, false);
		clip->setProgressionType(AutomationClip::ProgressionType::Linear);

		const auto result = ok("get_automation", {{"clip", "tracks/\"Auto\"/clips/0"}});
		QCOMPARE(result["clip"].toObject()["path"].toString(), QString("tracks/\"Auto\"/clips/0"));
		QCOMPARE(result["clip"].toObject()["start"].toInt(), 0);
		QCOMPARE(result["clip"].toObject()["length"].toInt(), 192);
		QCOMPARE(result["progression"].toString(), QString("linear"));
		QCOMPARE(result["tension"].toDouble(), 1.0);
		QCOMPARE(result["min"].toDouble(), 0.0);
		QCOMPARE(result["max"].toDouble(), 200.0);

		const auto targets = result["targets"].toArray();
		QCOMPARE(targets.size(), 1);
		QCOMPARE(targets[0].toObject()["path"].toString(), QString("tracks/\"Bass\"/knobs/\"Volume\""));
		QVERIFY(targets[0].toObject()["handle"].toString().startsWith(m_api->gen() + ":knob:"));

		const auto points = result["points"].toArray();
		QCOMPARE(points.size(), 2);
		auto first = points[0].toObject();
		QCOMPARE(first["start"].toInt(), 0);
		QCOMPARE(first["value"].toDouble(), 100.0);
		QCOMPARE(first["out_value"].toDouble(), 100.0);
		QVERIFY(first.contains("in_tan"));
		QVERIFY(first.contains("out_tan"));
		QCOMPARE(first["locked_tan"].toBool(), false);
		auto second = points[1].toObject();
		QCOMPARE(second["start"].toInt(), 96);
		QCOMPARE(second["value"].toDouble(), 50.0);
		QCOMPARE(second["out_value"].toDouble(), 150.0);

		// The knob handle of a target resolves
		QCOMPARE(ok("list_params", {{"target", targets[0].toObject()["handle"]}})["knobs"].toArray().size(), 1);
	}

	void getAutomationOfTargetOutsideATrack()
	{
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		clip->addObject(&Engine::getSong()->tempoModel());
		const auto result = ok("get_automation", {{"clip", "tracks/0/clips/0"}});
		const auto target = result["targets"].toArray()[0].toObject();
		QVERIFY(target["path"].isNull());
		QVERIFY(target["handle"].isNull());
		QVERIFY(!target["name"].toString().isEmpty());
		QCOMPARE(result["max"].toDouble(), static_cast<double>(Engine::getSong()->tempoModel().maxValue()));
	}

	// -----------------------------------------------------------------------
	// duplicate_clip
	// -----------------------------------------------------------------------

	void duplicateMidiClip()
	{
		auto* bass = addInstrumentTrack("Bass");
		auto* source = addMidiClip(bass, 96);
		source->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);
		source->setName("Riff");
		source->setMuted(true);
		Engine::projectJournal()->clearJournal();

		// With no count and no start: one copy at the end of the source
		const auto result = ok("duplicate_clip", {{"clip", "tracks/0/clips/0"}});
		const auto sourceRef = result["source"].toObject();
		QCOMPARE(sourceRef["path"].toString(), QString("tracks/\"Bass\"/clips/0"));
		QVERIFY(sourceRef["handle"].toString().startsWith(m_api->gen() + ":clip:"));
		const auto copies = result["copies"].toArray();
		QCOMPARE(copies.size(), 1);
		const auto copy = copies[0].toObject();
		QCOMPARE(copy["kind"].toString(), QString("midi"));
		QCOMPARE(copy["start"].toInt(), 96 + 192);
		QCOMPARE(copy["length"].toInt(), 192);
		QCOMPARE(copy["index"].toInt(), 1);
		QCOMPARE(copy["path"].toString(), QString("tracks/\"Bass\"/clips/1"));
		QCOMPARE(copy["name"].toString(), QString("Riff"));
		QCOMPARE(copy["muted"].toBool(), true);
		QCOMPARE(copy["note_count"].toInt(), 1);
		QCOMPARE(result["overlaps"].toArray().size(), 0);
		QVERIFY(Engine::getSong()->isModified());

		// The copy is independent of the source
		QCOMPARE(bass->numOfClips(), 2);
		auto* copied = dynamic_cast<MidiClip*>(bass->getClip(1));
		QCOMPARE(copied->instrumentTrack(), bass);
		source->addNote(Note{TimePos{48}, TimePos{96}, 62}, false);
		QCOMPARE(copied->notes().size(), std::size_t{1});
		QCOMPARE(copied->notes()[0]->key(), 60);
	}

	void duplicateClipOfEveryKind()
	{
		auto* bass = addInstrumentTrack("Bass");
		auto* automation = addAutomationClip(addAutomationTrack("Auto"), 0);
		automation->addObject(bass->volumeModel());
		automation->putValue(TimePos{0}, 20.f);
		automation->putValue(TimePos{96}, 80.f);
		auto* drums = Track::create(Track::Type::Sample, Engine::getSong());
		drums->setName("Drums");
		drums->createClip(TimePos{0});
		auto* beat = addPatternTrack("Beat");
		beat->createClip(TimePos{0});
		addPatternRow("Kick");
		Engine::projectJournal()->clearJournal();

		for (const auto& [name, kind] : std::vector<std::pair<QString, QString>>{
			{"Auto", "automation"}, {"Drums", "sample"}, {"Beat", "pattern"}})
		{
			const auto result = ok("duplicate_clip", {{"clip", QString("tracks/\"%1\"/clips/0").arg(name)}});
			const auto copy = result["copies"].toArray()[0].toObject();
			QCOMPARE(copy["kind"].toString(), kind);
			QCOMPARE(copy["index"].toInt(), 1);
			QVERIFY(copy["start"].toInt() > 0);
		}
		QCOMPARE(drums->numOfClips(), 2);
		QCOMPARE(beat->numOfClips(), 2);

		// An automation copy keeps the linked knob and the points
		auto* copied = dynamic_cast<AutomationClip*>(Engine::getSong()->tracks()[1]->getClip(1));
		QCOMPARE(copied->objects().size(), std::size_t{1});
		QCOMPARE(copied->objects()[0].data(), static_cast<AutomatableModel*>(bass->volumeModel()));
		QCOMPARE(copied->getTimeMap().size(), automation->getTimeMap().size());
		QCOMPARE(copied->valueAt(TimePos{96}), 80.f);

		// Each call is one undo step
		Engine::projectJournal()->undo();
		Engine::projectJournal()->undo();
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(drums->numOfClips(), 1);
		QCOMPARE(beat->numOfClips(), 1);
	}

	void duplicateClipCountAndStart()
	{
		auto* bass = addInstrumentTrack("Bass");
		auto* source = addMidiClip(bass, 0);
		source->setAutoResize(false);
		source->changeLength(TimePos{96});
		Engine::projectJournal()->clearJournal();

		const auto result = ok("duplicate_clip", {{"clip", "tracks/0/clips/0"}, {"count", 3}, {"start", 768}});
		const auto copies = result["copies"].toArray();
		QCOMPARE(copies.size(), 3);
		for (auto i = 0; i < 3; ++i)
		{
			const auto copy = copies[i].toObject();
			QCOMPARE(copy["start"].toInt(), 768 + i * 96);
			QCOMPARE(copy["length"].toInt(), 96);
			QCOMPARE(copy["index"].toInt(), i + 1);
		}
		QCOMPARE(bass->numOfClips(), 4);
		for (auto i = 1; i < 4; ++i) { QVERIFY(!bass->getClip(i)->getAutoResize()); }

		// With no start, the copies go after the source
		const auto after = ok("duplicate_clip", {{"clip", "tracks/0/clips/0"}, {"count", 2}})["copies"].toArray();
		QCOMPARE(after[0].toObject()["start"].toInt(), 96);
		QCOMPARE(after[1].toObject()["start"].toInt(), 192);
	}

	void duplicateClipToAnotherTrack()
	{
		auto* bass = addInstrumentTrack("Bass");
		auto* lead = addInstrumentTrack("Lead");
		addMidiClip(bass, 0)->addNote(Note{TimePos{48}, TimePos{0}, 60}, false);
		addMidiClip(lead, 384);
		Engine::projectJournal()->clearJournal();

		const auto result = ok("duplicate_clip", {{"clip", "tracks/\"Bass\"/clips/0"}, {"track", "tracks/\"Lead\""},
			{"start", 0}, {"count", 2}});
		const auto copies = result["copies"].toArray();
		QCOMPARE(copies[0].toObject()["path"].toString(), QString("tracks/\"Lead\"/clips/0"));
		QCOMPARE(copies[1].toObject()["path"].toString(), QString("tracks/\"Lead\"/clips/1"));
		QCOMPARE(copies[0].toObject()["note_count"].toInt(), 1);
		QCOMPARE(bass->numOfClips(), 1);
		QCOMPARE(lead->numOfClips(), 3);
		auto* copied = dynamic_cast<MidiClip*>(lead->getClip(0));
		QCOMPARE(copied->getTrack(), static_cast<Track*>(lead));
		QCOMPARE(copied->instrumentTrack(), lead);

		// Overlaps are checked on the target track: 192..384 only touches the clip at 384
		QCOMPARE(result["overlaps"].toArray().size(), 0);

		// One undo step on the target track
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(lead->numOfClips(), 1);
	}

	void duplicateClipListsOverlaps()
	{
		auto* bass = addInstrumentTrack("Bass");
		addMidiClip(bass, 0);
		addMidiClip(bass, 288);
		addMidiClip(bass, 576);
		Engine::projectJournal()->clearJournal();

		// The copy is 192..384. It overlaps the clip at 288 and touches the source.
		const auto result = ok("duplicate_clip", {{"clip", "tracks/0/clips/0"}});
		const auto copy = result["copies"].toArray()[0].toObject();
		const auto overlaps = result["overlaps"].toArray();
		QCOMPARE(overlaps.size(), 1);
		const auto overlap = overlaps[0].toObject();
		QCOMPARE(overlap["copy"].toObject()["handle"].toString(), copy["handle"].toString());
		QCOMPARE(overlap["copy"].toObject()["path"].toString(), copy["path"].toString());
		const auto clip = overlap["clip"].toObject();
		QCOMPARE(clip["start"].toInt(), 288);
		QCOMPARE(clip["length"].toInt(), 192);
		QCOMPARE(clip["path"].toString(), QString("tracks/\"Bass\"/clips/2"));
		QVERIFY(clip["handle"].toString().startsWith(m_api->gen() + ":clip:"));

		// Nothing is removed
		QCOMPARE(bass->numOfClips(), 4);
	}

	void duplicateClipIsOneSocketUndo()
	{
		auto* bass = addInstrumentTrack("Bass");
		addMidiClip(bass, 0);
		Engine::projectJournal()->clearJournal();

		ok("duplicate_clip", {{"clip", "tracks/0/clips/0"}, {"count", 16}});
		QCOMPARE(bass->numOfClips(), 17);
		ok("undo");
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(bass->numOfClips(), 1);
		ok("redo");
		QCOMPARE(bass->numOfClips(), 17);
		QCOMPARE(bass->getClip(16)->startPosition().getTicks(), 16 * 192);
	}

	void duplicateClipBadParams()
	{
		addMidiClip(addInstrumentTrack("Bass"), 0);
		addAutomationTrack("Auto");
		addPatternTrack("Beat");
		addPatternRow("Kick");
		Engine::projectJournal()->clearJournal();

		// A target track of another kind
		for (const auto& track : {"tracks/\"Auto\"", "tracks/\"Beat\""})
		{
			const auto error = fail("duplicate_clip", {{"clip", "tracks/0/clips/0"}, {"track", track}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["reason"].toString(), QString("wrong_track_type"));
			QCOMPARE(error.data["param"].toString(), QString("track"));
		}

		// A Pattern Editor row as the target, and a Pattern Editor cell as the source
		auto error = fail("duplicate_clip", {{"clip", "tracks/0/clips/0"}, {"track", "pattern_editor/0"}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("fixed_clip"));
		QCOMPARE(error.data["param"].toString(), QString("track"));
		error = fail("duplicate_clip", {{"clip", "pattern_editor/0/clips/0"}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data["reason"].toString(), QString("fixed_clip"));
		QCOMPARE(error.data["param"].toString(), QString("clip"));

		for (const auto& [param, value] : std::vector<std::pair<QString, QJsonValue>>{
			{"count", 0}, {"count", 257}, {"count", 1.5}, {"count", "2"}, {"start", -1}, {"start", 1.5},
			{"every", 4}})
		{
			error = fail("duplicate_clip", {{"clip", "tracks/0/clips/0"}, {param, value}});
			QCOMPARE(error.code, int{ControlError::InvalidParams});
			QCOMPARE(error.data["param"].toString(), param);
		}
		error = fail("duplicate_clip", {{"clip", "tracks/0"}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_object"));
		error = fail("duplicate_clip", {});
		QCOMPARE(error.data["param"].toString(), QString("clip"));

		// An error changes nothing
		QCOMPARE(Engine::getSong()->tracks().front()->numOfClips(), 1);
		QCOMPARE(Engine::patternStore()->tracks().front()->numOfClips(), 1);
		QVERIFY(!Engine::projectJournal()->canUndo());

		// count 256 is allowed
		QCOMPARE(ok("duplicate_clip", {{"clip", "tracks/0/clips/0"}, {"count", 256}})["copies"].toArray().size(), 256);
	}

	void getAutomationNeedsAnAutomationClip()
	{
		addMidiClip(addInstrumentTrack("Bass"), 0);
		const auto error = fail("get_automation", {{"clip", "tracks/0/clips/0"}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_clip_kind"));
		QCOMPARE(error.data["kind"].toString(), QString("midi"));
		QCOMPARE(fail("set_automation", {{"clip", "tracks/0/clips/0"}, {"replace", QJsonArray{}}})
			.data["reason"].toString(), QString("wrong_clip_kind"));
		QCOMPARE(fail("set_automation_targets", {{"clip", "tracks/0/clips/0"}, {"add", QJsonArray{}}})
			.data["reason"].toString(), QString("wrong_clip_kind"));
	}

	void setAutomationReplace()
	{
		auto* clip = volumeClip();
		clip->putValue(TimePos{0}, 100, false);
		Engine::projectJournal()->clearJournal();

		const auto result = ok("set_automation", {{"clip", "tracks/1/clips/0"},
			{"replace", QJsonArray{point(0, 20), point(96, 180), point(5, 60.5)}},
			{"progression", "linear"}, {"tension", 0.5}});
		QCOMPARE(result["added"].toInt(), 3);
		QCOMPARE(result["removed"].toInt(), 1);
		QCOMPARE(result["point_count"].toInt(), 3);
		QCOMPARE(result["progression"].toString(), QString("linear"));
		QCOMPARE(result["tension"].toDouble(), 0.5);
		QCOMPARE(result["clip"].toObject()["path"].toString(), QString("tracks/\"Auto\"/clips/0"));
		QVERIFY(Engine::getSong()->isModified());

		// The positions are not quantized
		const auto& map = clip->getTimeMap();
		QCOMPARE(map.size(), 3);
		QCOMPARE(map.firstKey(), 0);
		QVERIFY(map.contains(5));
		QCOMPARE(map[5].getInValue(), 60.5f);
		QCOMPARE(map[96].getInValue(), 180.f);
		QCOMPARE(clip->progressionType(), AutomationClip::ProgressionType::Linear);
		QCOMPARE(clip->getTension(), 0.5f);

		// One call is one undo step
		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->getTimeMap().size(), 1);
		QCOMPARE(clip->getTimeMap()[0].getInValue(), 100.f);
		QCOMPARE(clip->progressionType(), AutomationClip::ProgressionType::Discrete);
	}

	void setAutomationAddAndRemove()
	{
		auto* clip = volumeClip();
		clip->putValue(TimePos{0}, 100, false);
		clip->putValue(TimePos{48}, 120, false);
		Engine::projectJournal()->clearJournal();

		// Removes happen before adds, so this changes the value at 48
		const auto result = ok("set_automation", {{"clip", "tracks/1/clips/0"},
			{"remove", QJsonArray{48}}, {"add", QJsonArray{point(48, 10), point(192, 0)}}});
		QCOMPARE(result["added"].toInt(), 2);
		QCOMPARE(result["removed"].toInt(), 1);
		QCOMPARE(result["point_count"].toInt(), 3);
		QCOMPARE(clip->getTimeMap()[48].getInValue(), 10.f);
		QCOMPARE(clip->getTimeMap()[0].getInValue(), 100.f);

		Engine::projectJournal()->undo();
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->getTimeMap()[48].getInValue(), 120.f);
		QCOMPARE(clip->getTimeMap().size(), 2);
	}

	void setAutomationOutValueAndTangents()
	{
		auto* clip = volumeClip();
		ok("set_automation", {{"clip", "tracks/1/clips/0"}, {"progression", "cubic"}, {"replace", QJsonArray{
			QJsonObject{{"start", 0}, {"value", 10}, {"out_value", 40}, {"in_tan", 0}, {"out_tan", 0.5}},
			point(96, 100)}}});
		QCOMPARE(clip->progressionType(), AutomationClip::ProgressionType::CubicHermite);

		const auto points = ok("get_automation", {{"clip", "tracks/1/clips/0"}})["points"].toArray();
		const auto first = points[0].toObject();
		QCOMPARE(first["value"].toDouble(), 10.0);
		QCOMPARE(first["out_value"].toDouble(), 40.0);
		QCOMPARE(first["in_tan"].toDouble(), 0.0);
		QCOMPARE(first["out_tan"].toDouble(), 0.5);
		QCOMPARE(first["locked_tan"].toBool(), true);
		QCOMPARE(points[1].toObject()["locked_tan"].toBool(), false);
	}

	void setAutomationValuesAreInKnobUnitsOnALogKnob()
	{
		auto* clip = volumeClip();
		auto* knob = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front())->volumeModel();
		knob->setScaleLogarithmic(true);

		ok("set_automation", {{"clip", "tracks/1/clips/0"}, {"replace", QJsonArray{point(0, 50)}}});
		// The clip stores the inverse scaled value, which the knob scales back
		QCOMPARE(clip->getTimeMap()[0].getInValue(), knob->inverseScaledValue(50));
		QVERIFY(clip->getTimeMap()[0].getInValue() != 50.f);
		const auto value = ok("get_automation", {{"clip", "tracks/1/clips/0"}})["points"].toArray()[0]
			.toObject()["value"].toDouble();
		QVERIFY2(std::abs(value - 50.0) < 0.01, qPrintable(QString::number(value)));
	}

	void setAutomationNothingToDoTakesNoCheckpoint()
	{
		auto* clip = volumeClip();
		clip->putValue(TimePos{0}, 100, false);
		Engine::projectJournal()->clearJournal();
		for (const auto& params : {
			QJsonObject{{"clip", "tracks/1/clips/0"}},
			QJsonObject{{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{}}, {"remove", QJsonArray{}}},
			QJsonObject{{"clip", "tracks/1/clips/0"}, {"progression", "discrete"}, {"tension", 1}}})
		{
			const auto result = ok("set_automation", params);
			QCOMPARE(result["added"].toInt(), 0);
			QCOMPARE(result["removed"].toInt(), 0);
			QCOMPARE(result["point_count"].toInt(), 1);
		}
		QVERIFY(!Engine::projectJournal()->canUndo());

		// replace [] clears the clip and takes a checkpoint
		QCOMPARE(ok("set_automation", {{"clip", "tracks/1/clips/0"}, {"replace", QJsonArray{}}})["point_count"].toInt(),
			0);
		QVERIFY(Engine::projectJournal()->canUndo());
	}

	void setAutomationErrorsChangeNothing_data()
	{
		QTest::addColumn<QJsonObject>("params");
		QTest::addColumn<QString>("param");
		QTest::addColumn<QString>("reason");

		const auto clip = QString("tracks/1/clips/0");
		const auto tangents = QJsonObject{{"start", 96}, {"value", 1}, {"in_tan", 0}, {"out_tan", 0}};

		QTest::newRow("replace with add") << QJsonObject{{"clip", clip},
			{"replace", QJsonArray{}}, {"add", QJsonArray{point(0, 1)}}} << "replace" << "conflicting_params";
		QTest::newRow("replace with remove") << QJsonObject{{"clip", clip},
			{"replace", QJsonArray{}}, {"remove", QJsonArray{0}}} << "replace" << "conflicting_params";
		QTest::newRow("value too high") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{point(96, 1), point(97, 201)}}} << "add" << "out_of_range";
		QTest::newRow("out_value too low") << QJsonObject{{"clip", clip}, {"add", QJsonArray{
			QJsonObject{{"start", 96}, {"value", 1}, {"out_value", -1}}}}} << "add" << "out_of_range";
		QTest::newRow("value not a number") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{QJsonObject{{"start", 96}, {"value", "loud"}}}}} << "add" << "bad_point";
		QTest::newRow("no value") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{QJsonObject{{"start", 96}}}}} << "add" << "bad_point";
		QTest::newRow("negative start") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{point(-1, 1)}}} << "add" << "bad_point";
		QTest::newRow("unknown field") << QJsonObject{{"clip", clip}, {"add", QJsonArray{
			QJsonObject{{"start", 96}, {"value", 1}, {"curve", 1}}}}} << "add" << "bad_point";
		QTest::newRow("not an object") << QJsonObject{{"clip", clip}, {"add", QJsonArray{96}}} << "add" << "bad_point";
		QTest::newRow("duplicate with remaining point") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{point(96, 1), point(0, 1)}}} << "add" << "duplicate_point";
		QTest::newRow("duplicate in replace") << QJsonObject{{"clip", clip},
			{"replace", QJsonArray{point(5, 1), point(5, 2)}}} << "replace" << "duplicate_point";
		QTest::newRow("point not found") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{point(96, 1)}}, {"remove", QJsonArray{0, 7}}} << "remove" << "point_not_found";
		QTest::newRow("remove not a tick") << QJsonObject{{"clip", clip},
			{"remove", QJsonArray{QJsonObject{{"start", 0}}}}} << "remove" << "bad_point";
		QTest::newRow("tangents need cubic") << QJsonObject{{"clip", clip},
			{"add", QJsonArray{tangents}}} << "add" << "bad_point";
		QTest::newRow("one tangent") << QJsonObject{{"clip", clip}, {"progression", "cubic"}, {"add", QJsonArray{
			QJsonObject{{"start", 96}, {"value", 1}, {"in_tan", 0}}}}} << "add" << "bad_point";
		QTest::newRow("unknown progression") << QJsonObject{{"clip", clip},
			{"progression", "smooth"}, {"add", QJsonArray{point(96, 1)}}} << "progression" << "unknown_option";
		QTest::newRow("tension too high") << QJsonObject{{"clip", clip},
			{"tension", 1.5}, {"add", QJsonArray{point(96, 1)}}} << "tension" << "out_of_range";
		QTest::newRow("tension not a number") << QJsonObject{{"clip", clip},
			{"tension", "high"}, {"add", QJsonArray{point(96, 1)}}} << "tension" << "bad_value";
		QTest::newRow("add not an array") << QJsonObject{{"clip", clip}, {"add", point(96, 1)}} << "add" << "";
	}

	void setAutomationErrorsChangeNothing()
	{
		QFETCH(QJsonObject, params);
		QFETCH(QString, param);
		QFETCH(QString, reason);

		auto* clip = volumeClip();
		clip->putValue(TimePos{0}, 100, false);
		Engine::projectJournal()->clearJournal();

		const auto error = fail("set_automation", params);
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["param"].toString(), param);
		if (!reason.isEmpty()) { QCOMPARE(error.data["reason"].toString(), reason); }
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(clip->getTimeMap().size(), 1);
		QCOMPARE(clip->getTimeMap()[0].getInValue(), 100.f);
		QCOMPARE(clip->progressionType(), AutomationClip::ProgressionType::Discrete);
		QCOMPARE(clip->getTension(), 1.f);
	}

	void setAutomationTargetsLinksAndUnlinks()
	{
		auto* bass = addInstrumentTrack("Bass");
		auto* lead = addInstrumentTrack("Lead");
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		Engine::projectJournal()->clearJournal();

		auto result = ok("set_automation_targets", {{"clip", "tracks/2/clips/0"},
			{"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Volume\"", "tracks/\"Lead\"/knobs/\"Volume\""}}});
		QCOMPARE(result["linked"].toInt(), 2);
		QCOMPARE(result["unlinked"].toInt(), 0);
		QCOMPARE(result["targets"].toArray().size(), 2);
		QCOMPARE(result["targets"].toArray()[1].toObject()["path"].toString(),
			QString("tracks/\"Lead\"/knobs/\"Volume\""));
		QCOMPARE(result["max"].toDouble(), 200.0);
		QCOMPARE(clip->objects().size(), std::size_t{2});
		QVERIFY(clip->objects()[0] == bass->volumeModel());
		QVERIFY(Engine::getSong()->isModified());
		// LMMS puts a first point at the value of the first knob
		QCOMPARE(clip->getTimeMap().size(), 1);
		QCOMPARE(clip->getTimeMap()[0].getInValue(), 100.f);

		// A knob that is already linked is no change
		result = ok("set_automation_targets", {{"clip", "tracks/2/clips/0"},
			{"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Volume\""}}});
		QCOMPARE(result["linked"].toInt(), 0);
		QCOMPARE(clip->objects().size(), std::size_t{2});

		// By handle too
		const auto handle = ok("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Volume\""}})["knobs"].toArray()[0]
			.toObject()["handle"].toString();
		result = ok("set_automation_targets", {{"clip", "tracks/2/clips/0"}, {"remove", QJsonArray{handle}}});
		QCOMPARE(result["unlinked"].toInt(), 1);
		QCOMPARE(clip->objects().size(), std::size_t{1});
		QVERIFY(clip->objects()[0] == lead->volumeModel());
		QVERIFY(!AutomationClip::isAutomated(bass->volumeModel()));

		// No undo step: the GUI takes none, and undo does not restore links
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void undoAndRedoOfTrackKeepAutomationOfItsKnobs()
	{
		auto* bass = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(bass)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		const auto knob = QString("tracks/0/knobs/\"TripleOscillator\"/\"Osc 1 volume\"");
		ok("set_automation_targets", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{knob}}});
		const auto oldKnob = QPointer<AutomatableModel>(clip->objects()[0]);
		Engine::projectJournal()->clearJournal();
		ok("rename_track", {{"track", "tracks/0"}, {"name", "Low"}});

		// The state of the track has no automation clip. Its undo and its redo make
		// the instrument and its knobs again.
		for (const auto* method : {"undo", "redo", "undo"})
		{
			QCOMPARE(ok(method), QJsonObject{});
			QVERIFY(oldKnob.isNull());
			QCOMPARE(clip->objects().size(), std::size_t{1});
			const auto targets = ok("get_automation", {{"clip", "tracks/1/clips/0"}})["targets"].toArray();
			QCOMPARE(targets.size(), 1);
			const auto knobs = ok("list_params", {{"target", knob}})["knobs"].toArray();
			QCOMPARE(targets[0].toObject()["handle"], knobs[0].toObject()["handle"]);
		}
	}

	void undoAndRedoOfClipLinkEachKnobOnce()
	{
		auto* clip = volumeClip();
		Engine::projectJournal()->clearJournal();
		ok("set_automation", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{point(0, 50)}}});

		for (const auto* method : {"undo", "redo", "undo", "redo"})
		{
			QCOMPARE(ok(method), QJsonObject{});
			QCOMPARE(clip->objects().size(), std::size_t{1});
		}
	}

	void setAutomationTargetsUnlinkLastKnobRescalesPoints()
	{
		auto* clip = volumeClip();
		clip->putValues(TimePos{0}, 50, 150, false);
		clip->putValue(TimePos{96}, 200, false);

		// The same as the GUI: a clip with no knob is from 0 to 1, so the points move into that range
		const auto result = ok("set_automation_targets", {{"clip", "tracks/1/clips/0"},
			{"remove", QJsonArray{"tracks/0/knobs/\"Volume\""}}});
		QCOMPARE(result["targets"].toArray().size(), 0);
		QCOMPARE(result["min"].toDouble(), 0.0);
		QCOMPARE(result["max"].toDouble(), 1.0);
		QCOMPARE(clip->getTimeMap()[0].getInValue(), 0.25f);
		QCOMPARE(clip->getTimeMap()[0].getOutValue(), 0.75f);
		QCOMPARE(clip->getTimeMap()[96].getInValue(), 1.f);

		// The points fit the pan range now
		ok("set_automation_targets", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{"tracks/0/knobs/\"Panning\""}}});
		QCOMPARE(clip->objects().size(), std::size_t{1});
	}

	void setAutomationTargetsRangeMustFit()
	{
		auto* clip = volumeClip();
		clip->putValue(TimePos{0}, 150, false);

		// Pan is from -100 to 100, and the clip is from 0 to 200
		auto error = fail("set_automation_targets", {{"clip", "tracks/1/clips/0"},
			{"add", QJsonArray{"tracks/0/knobs/\"Panning\""}}});
		QCOMPARE(error.data["reason"].toString(), QString("range_mismatch"));
		QCOMPARE(error.data["param"].toString(), QString("add"));
		QCOMPARE(error.data["index"].toInt(), 0);
		QCOMPARE(clip->objects().size(), std::size_t{1});

		// Without the volume, the point at 150 does not fit the pan range
		error = fail("set_automation_targets", {{"clip", "tracks/1/clips/0"},
			{"remove", QJsonArray{"tracks/0/knobs/\"Volume\""}}, {"add", QJsonArray{"tracks/0/knobs/\"Panning\""}}});
		QCOMPARE(error.data["reason"].toString(), QString("points_out_of_range"));
		QCOMPARE(clip->objects().size(), std::size_t{1});

		// The link of the clip must have the same scale
		auto* lead = addInstrumentTrack("Lead");
		lead->volumeModel()->setScaleLogarithmic(true);
		error = fail("set_automation_targets", {{"clip", "tracks/1/clips/0"},
			{"add", QJsonArray{"tracks/\"Lead\"/knobs/\"Volume\""}}});
		QCOMPARE(error.data["reason"].toString(), QString("range_mismatch"));
	}

	void setAutomationTargetsBadParams()
	{
		auto* clip = volumeClip();
		addMidiClip(Engine::getSong()->tracks().front(), 0);

		auto error = fail("set_automation_targets", {{"clip", "tracks/1/clips/0"},
			{"remove", QJsonArray{"tracks/0/knobs/\"Panning\""}}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("target_not_found"));
		QCOMPARE(error.data["index"].toInt(), 0);
		error = fail("set_automation_targets", {{"clip", "tracks/1/clips/0"},
			{"remove", QJsonArray{"tracks/0/knobs/\"Volume\""}}, {"add", QJsonArray{"tracks/0/knobs/\"Volume\""}}});
		QCOMPARE(error.data["reason"].toString(), QString("conflicting_params"));
		for (const auto* address : {"tracks/0", "tracks/0/clips/0", "tracks/0/knobs/\"Envelopes/LFOs\""})
		{
			error = fail("set_automation_targets", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{address}}});
			QCOMPARE(error.data["reason"].toString(), QString("wrong_object"));
			QCOMPARE(error.data["param"].toString(), QString("add"));
		}
		error = fail("set_automation_targets", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{5}}});
		QCOMPARE(error.data["param"].toString(), QString("add"));
		error = fail("set_automation_targets", {{"clip", "tracks/1/clips/0"}});
		QCOMPARE(error.data["reason"].toString(), QString("no_params"));
		QCOMPARE(clip->objects().size(), std::size_t{1});
	}

	void findEffects()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		const auto builtIn = ok("find_effects");
		for (const auto& entry : builtIn["effects"].toArray()) { QCOMPARE(entry.toObject()["kind"].toString(), QString("built_in")); }
		QCOMPARE(ok("find_effects", {{"query", "AMPLIF"}})["effects"].toArray()[0].toObject()["name"].toString(),
			QString("amplifier"));
		const auto one = ok("find_effects", {{"limit", 1}});
		QCOMPARE(one["effects"].toArray().size(), 1);
		QVERIFY(one["truncated"].toBool());
		QCOMPARE(one["total"], builtIn["total"]);
		QCOMPARE(fail("find_effects", {{"limit", 0}}).data["reason"].toString(), QString("out_of_range"));
	}

	void effectEditsAreOneUndoStepEach()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		for (const auto& target : chainTargets())
		{
			auto* instrument = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front())->instrument();
			const auto amp = addEffect(target, "Amplifier");
			QCOMPARE(amp["path"].toString(), target + "/effects/\"Amplifier\"");
			QCOMPARE(amp["index"].toInt(), 0);
			ok("add_effect", {{"target", target}, {"plugin", "delay"}, {"position", 0}});
			QCOMPARE(effectNames(target), (QStringList{"Delay", "Amplifier"}));
			const auto moved = ok("move_effect", {{"effect", amp["handle"]}, {"position", 0}});
			QCOMPARE(moved["handle"], amp["handle"]);
			ok("move_effect", {{"effect", amp["handle"]}, {"position", 0}});
			ok("remove_effect", {{"effect", amp["handle"]}});
			QCOMPARE(fail("remove_effect", {{"effect", amp["handle"]}}).data["reason"].toString(), QString("not_found"));
			ok("undo");
			QCOMPARE(effectNames(target), (QStringList{"Amplifier", "Delay"}));
			ok("redo");
			QCOMPARE(effectNames(target), QStringList{"Delay"});
			QCOMPARE(undoAll(), 4);
			QVERIFY(effectNames(target).isEmpty());
			QVERIFY(!chainOf(target)->enabledModel()->value());
			QVERIFY(dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front())->instrument() == instrument);
			Engine::projectJournal()->clearJournal();
		}
	}

	void effectErrorsTakeNoCheckpoint()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		Track::create(Track::Type::Automation, Engine::getSong())->setName("Auto");
		const auto reason = [&](const QString& target, const QString& plugin, const QJsonValue& position) {
			return fail("add_effect", {{"target", target}, {"plugin", plugin}, {"position", position}}).data["reason"].toString();
		};
		QCOMPARE(reason("mixer/1", "amplifier", 1), QString("out_of_range"));
		QCOMPARE(reason("mixer/1", "amplifier", 0.5), QString("not_whole"));
		QCOMPARE(reason("mixer/1", "amplifier", "0"), QString("bad_value"));
		QCOMPARE(reason("mixer/1", "lv2effect", 0), QString("unsupported_effect"));
		QCOMPARE(reason("tracks/\"Auto\"", "amplifier", 0), QString("wrong_track_type"));
		QCOMPARE(reason("tracks/\"Bass\"/knobs/\"Volume\"", "amplifier", 0), QString("wrong_object"));
		const auto unknown = fail("add_effect", {{"target", "mixer/1"}, {"plugin", "Amplifer"}});
		QCOMPARE(unknown.data["reason"].toString(), QString("unknown_effect"));
		QVERIFY(unknown.data["matches"].toArray().contains("amplifier"));
		QCOMPARE(fail("remove_effect", {{"effect", "mixer/1/effects/0"}}).data["reason"].toString(), QString("path_not_found"));
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void effectKnobPathsResolve()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		for (const auto& target : chainTargets())
		{
			auto plugins = QStringList{"delay"};
			if (hasEcho()) { plugins << echoName(); }
			for (const auto& plugin : plugins)
			{
				const auto effect = addEffect(target, plugin);
				const auto knobs = allKnobs(effect["path"].toString());
				QCOMPARE(knobs[0].toObject()["name"].toString(), QString("Effect enabled"));
				QCOMPARE(knobs[1].toObject()["name"].toString(), QString("Wet/Dry mix"));
				QVERIFY(findByName(knobs, "Decay").isEmpty());
				auto paths = QSet<QString>{};
				for (const auto& item : knobs)
				{
					const auto knob = item.toObject();
					paths.insert(knob["path"].toString());
					for (const auto* key : {"path", "handle"})
					{
						const auto found = ok("list_params", {{"target", knob[key]}})["knobs"].toArray()[0].toObject();
						QCOMPARE(found["handle"], knob["handle"]);
						QCOMPARE(found["path"], knob["path"]);
					}
				}
				QCOMPARE(static_cast<int>(paths.size()), static_cast<int>(knobs.size()));
				const auto mono = plugin != "delay";
				QCOMPARE(!findByName(knobs, "Link channels").isEmpty(), mono);
				// The right copy of a mono effect is a group, and summary mode gives its count
				auto right = QJsonObject{};
				for (const auto& group : ok("list_params", {{"target", effect["path"]}})["groups"].toArray())
				{
					if (group.toObject()["name"].toString() == "Right channel") { right = group.toObject(); }
				}
				QCOMPARE(!right.isEmpty(), mono);
				if (mono)
				{
					QCOMPARE(right["path"].toString(), effect["path"].toString() + "/knobs/\"Right channel\"");
					const auto below = ok("list_params", {{"target", right["path"]}})["knobs"].toArray();
					QVERIFY(!below.isEmpty());
					QCOMPARE(right["count"].toInt(), below.size());
				}
				if (mono)
				{
					ok("set_param", {{"knob", findByName(knobs, "Link channels")["handle"]}, {"value", false}});
					const auto unlinked = allKnobs(effect["path"].toString());
					QCOMPARE(unlinked.size(), knobs.size());
					for (auto i = 0; i < knobs.size(); ++i) { QCOMPARE(unlinked[i].toObject()["path"], knobs[i].toObject()["path"]); }
				}
			}
			ok("set_param", {{"knob", target + "/knobs/\"Effects enabled\""}, {"value", false}});
			QVERIFY(!ok("list_effects", {{"target", target}})["enabled"].toBool());
		}
	}

	void automationOfEffectKnobSurvivesUndoAndRedo()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		addEffect("mixer/1", "amplifier");
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		ok("set_automation_targets", {{"clip", "tracks/\"Auto\"/clips/0"},
			{"add", QJsonArray{"mixer/1/effects/0/knobs/\"Wet/Dry mix\""}}});
		for (const auto count : {0, 1, 0, 1})
		{
			ok(count ? "redo" : "undo");
			QCOMPARE(static_cast<int>(clip->objects().size()), count);
		}
		// An undo of another edit must not drop the link
		Engine::projectJournal()->clearJournal();
		ok("remove_effect", {{"effect", "mixer/1/effects/0"}});
		ok("set_tempo", {{"bpm", 77}});
		ok("undo");
		ok("undo");
		QCOMPARE(clip->objects().size(), std::size_t{1});
	}

	void missingEffectKeepsItsData()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		for (const auto& target : chainTargets())
		{
			auto* chain = chainOf(target);
			addMissingEffect(chain);
			const auto entry = ok("list_effects", {{"target", target}})["effects"].toArray()[0].toObject();
			QCOMPARE(entry["kind"].toString(), QString("missing"));
			QVERIFY(entry["plugin"].isNull() && !entry.contains("enabled"));
			QVERIFY(allKnobs(entry["path"].toString()).isEmpty());
			ok("add_effect", {{"target", target}, {"plugin", "amplifier"}, {"position", 0}});
			// A save after the checkpoint must not take the data out of the undo step
			QVERIFY(savedXml(chain).contains("keep me"));
			ok("undo");
			QVERIFY(savedXml(chain).contains("keep me"));
			ok("remove_effect", {{"effect", target + "/effects/0"}});
			ok("undo");
			QVERIFY(savedXml(chain).contains("keep me"));
			Engine::projectJournal()->clearJournal();
		}
	}

	void displayOfLogKnobIsItsValue()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		addEffect("mixer/0", "compressor");
		for (const auto& item : allKnobs("mixer/0/effects/0"))
		{
			const auto knob = item.toObject();
			if (knob["type"] != "float" || knob["name"] != "Threshold") { continue; }
			const auto set = ok("set_param", {{"knob", knob["handle"]}, {"value", -8}});
			QVERIFY(std::abs(set["display"].toString().toDouble() + 8) < 0.01);
			return;
		}
		QFAIL("Compressor has no Threshold knob");
	}

	void effectAndChannelAddresses()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		auto* mixer = Engine::mixer();
		const auto other = mixer->createChannel();
		mixer->mixerChannel(other)->m_name = "Other";
		mixer->mixerChannel(0)->m_name = "Master";

		// The master is always mixer/0. A unique name also resolves.
		const auto master = ok("list_effects", {{"target", "mixer/\"Master\""}})["target"].toObject();
		QCOMPARE(master["path"].toString(), QString("mixer/0"));
		QVERIFY(master["handle"].toString().startsWith(m_api->gen() + ":channel:"));

		// A channel handle stays correct after a rename, a move and a removal of another channel
		const auto drums = ok("list_effects", {{"target", "mixer/1"}})["target"].toObject();
		QCOMPARE(drums["path"].toString(), QString("mixer/\"Drums\""));
		mixer->mixerChannel(1)->m_name = "Beats";
		QCOMPARE(ok("list_effects", {{"target", drums["handle"]}})["target"].toObject()["path"].toString(),
			QString("mixer/\"Beats\""));
		mixer->moveChannelLeft(2);
		QCOMPARE(ok("list_effects", {{"target", drums["handle"]}})["target"].toObject()["path"].toString(),
			QString("mixer/\"Beats\""));
		QCOMPARE(mixer->mixerChannel(2)->m_name, QString("Beats"));
		mixer->deleteChannel(1);
		QCOMPARE(mixer->mixerChannel(1)->m_name, QString("Beats"));
		ok("list_effects", {{"target", drums["handle"]}});
		const auto gone = QString("%1:channel:%2").arg(m_api->gen()).arg(Engine::mixer()->mixerChannel(0)->m_muteModel.id());
		QCOMPARE(fail("list_effects", {{"target", gone}}).data["reason"].toString(), QString("wrong_kind"));

		// Two effects with the same name use index paths, and the name is ambiguous
		const auto first = addEffect("mixer/1", "amplifier");
		const auto second = addEffect("mixer/1", "amplifier");
		QCOMPARE(first["path"].toString(), QString("mixer/\"Beats\"/effects/\"Amplifier\""));
		QCOMPARE(ok("list_effects", {{"target", "mixer/1"}})["effects"].toArray()[0].toObject()["path"].toString(),
			QString("mixer/\"Beats\"/effects/0"));
		QCOMPARE(second["path"].toString(), QString("mixer/\"Beats\"/effects/1"));
		const auto error = fail("list_params", {{"target", "mixer/1/effects/\"Amplifier\""}});
		QCOMPARE(error.data["reason"].toString(), QString("ambiguous_path"));
		QCOMPARE(error.data["matches"].toArray()[1].toObject()["handle"], second["handle"]);

		// An effect handle stays correct after a move, and is not a track
		ok("move_effect", {{"effect", second["handle"]}, {"position", 0}});
		QCOMPARE(ok("list_params", {{"target", second["handle"]}})["target"].toObject()["path"].toString(),
			QString("mixer/\"Beats\"/effects/0"));
		QCOMPARE(fail("list_tracks", {{"track", second["handle"]}}).data["reason"].toString(), QString("wrong_object"));
		QCOMPARE(fail("move_effect", {{"effect", "mixer/1"}, {"position", 0}}).data["reason"].toString(),
			QString("wrong_object"));
		const auto wrongKind = QString("%1:effect:%2").arg(m_api->gen()).arg(Engine::getSong()->tracks().front()->id());
		QCOMPARE(fail("remove_effect", {{"effect", wrongKind}}).data["reason"].toString(), QString("wrong_kind"));
		for (const auto position : {-1, 2})
		{
			QCOMPARE(fail("move_effect", {{"effect", second["handle"]}, {"position", position}}).data["reason"]
				.toString(), QString("out_of_range"));
		}
		ok("move_effect", {{"effect", second["handle"]}, {"position", 1}});

		// An undo of a chain step makes the effects again, so their handles are stale
		ok("undo");
		QCOMPARE(fail("list_params", {{"target", second["handle"]}}).data["reason"].toString(), QString("not_found"));
	}

	void effectsOnSampleTracksAndPatternRows()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		Track::create(Track::Type::Sample, Engine::getSong())->setName("Loop");
		addEffect("tracks/\"Loop\"", "amplifier");
		QCOMPARE(ok("list_tracks")["tracks"].toArray()[0].toObject()["effect_count"].toInt(), 1);

		ok("add_instrument_track", {{"plugin", "tripleoscillator"}, {"name", "Kick"}, {"container", "pattern_editor"}});
		const auto effect = addEffect("pattern_editor/\"Kick\"", "delay");
		QCOMPARE(effect["path"].toString(), QString("pattern_editor/\"Kick\"/effects/\"Delay\""));
		const auto knobs = allKnobs(effect["path"].toString());
		// Delay has three tempo-sync knobs. Their "Numerator" and "Denominator" are left out.
		QVERIFY(!findByName(knobs, "Delay samples").isEmpty());
		QVERIFY(findByName(knobs, "Numerator").isEmpty());
		QVERIFY(findByName(knobs, "Denominator").isEmpty());

		// A pattern track has no effects
		Track::create(Track::Type::Pattern, Engine::getSong())->setName("Beat");
		const auto error = fail("list_effects", {{"target", "tracks/\"Beat\""}});
		QCOMPARE(error.data["reason"].toString(), QString("wrong_track_type"));
		QCOMPARE(error.data["type"].toString(), QString("pattern"));
	}

	void savedProjectHasNoJournalDataOfTheChain()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		addEffect("tracks/\"Bass\"", "amplifier");
		addEffect("mixer/1", "amplifier");
		auto dir = QTemporaryDir{};
		const auto file = dir.filePath("song.mmp");
		ok("save_project", {{"path", file}});
		auto project = QFile{file};
		QVERIFY(project.open(QIODevice::ReadOnly));
		auto doc = QDomDocument{};
		QVERIFY(doc.setContent(&project));
		const auto chains = doc.elementsByTagName("fxchain");
		QCOMPARE(chains.size(), 3);
		for (auto i = 0; i < chains.size(); ++i)
		{
			QVERIFY(chains.item(i).toElement().firstChildElement("journallingObject").isNull());
		}
	}

	// -----------------------------------------------------------------------
	// Knob data: unit, time_ms, options, unused and description
	// -----------------------------------------------------------------------

	void knobTableEntriesFindKnobs()
	{
		checkKnobTable();
	}

	void knobTableEntriesFindKnobsInGerman()
	{
		// The table compares the translated text, so it must also work in a translated LMMS
		const auto file = QString(LMMS_TEST_LOCALE_DIR) + "/de.qm";
		if (!QFileInfo::exists(file)) { QSKIP("de.qm is not built"); }
		auto translator = QTranslator{};
		QVERIFY(translator.load(file));
		QCoreApplication::installTranslator(&translator);
		checkKnobTable();
		QCoreApplication::removeTranslator(&translator);
	}

	void pitchGivesUnitAndTheKnobThatSetsItsRange()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto pitch = QString("tracks/\"Bass\"/knobs/\"Pitch\"");
		auto knob = ok("list_params", {{"target", pitch}})["knobs"].toArray()[0].toObject();
		QCOMPARE(knob["unit"].toString(), QString("cents"));
		QCOMPARE(knob["max"].toDouble(), 100.0);
		QVERIFY(knob["description"].toString().contains("\"Pitch range\""));

		const auto range = ok("set_param", {{"knob", "tracks/\"Bass\"/knobs/\"Pitch range\""}, {"value", 12}});
		QCOMPARE(range["unit"].toString(), QString("semitones"));
		knob = ok("list_params", {{"target", pitch}})["knobs"].toArray()[0].toObject();
		QCOMPARE(knob["unit"].toString(), QString("cents"));
		QCOMPARE(knob["min"].toDouble(), -1200.0);
		QCOMPARE(knob["max"].toDouble(), 1200.0);
	}

	void envelopeAndLfoTimes()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Envelopes/LFOs\"/\"Volume\"/");

		const auto attack = ok("set_param", {{"knob", volume + "\"Env attack\""}, {"value", 0.5}});
		QCOMPARE(attack["time_ms"].toDouble(), 1250.0);
		QVERIFY(!attack.contains("unit"));
		QCOMPARE(attack["description"].toString(), QString("Time = 5 s x value^2."));

		// The decay uses value x (1 - sustain): 5000 ms x (0.5 x 0.5)^2
		ok("set_param", {{"knob", volume + "\"Env sustain\""}, {"value", 0.5}});
		const auto decay = ok("set_param", {{"knob", volume + "\"Env decay\""}, {"value", 0.5}});
		QCOMPARE(decay["time_ms"].toDouble(), 312.5);
		QVERIFY(decay["description"].toString().contains("Env sustain"));

		// LFO pre-delay: 20 s x value^2
		const auto predelay = ok("set_param", {{"knob", volume + "\"LFO pre-delay\""}, {"value", 0.5}});
		QCOMPARE(predelay["time_ms"].toDouble(), 5000.0);

		// "LFO frequency" is a period: 20 s x value, or 0.2 s x value with x 100 on
		auto period = ok("set_param", {{"knob", volume + "\"LFO frequency\""}, {"value", 0.1}});
		QCOMPARE(period["time_ms"].toDouble(), 2000.0);
		QVERIFY(period["description"].toString().contains("period"));
		ok("set_param", {{"knob", volume + "\"LFO frequency x 100\""}, {"value", true}});
		period = ok("list_params", {{"target", volume + "\"LFO frequency\""}})["knobs"].toArray()[0].toObject();
		QCOMPARE(period["time_ms"].toDouble(), 20.0);

		// A tempo-sync knob whose value is in ms gives its unit and no time_ms
		const auto arpTime = ok("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Arpeggio\"/\"Arpeggio time\""}})
			["knobs"].toArray()[0].toObject();
		QCOMPARE(arpTime["unit"].toString(), QString("ms"));
		QVERIFY(!arpTime.contains("time_ms"));
	}

	void lfoWaveShapeHasSixNamedValues()
	{
		addInstrumentTrack("Bass");
		const auto shape = ok("list_params", {{"target",
			"tracks/\"Bass\"/knobs/\"Envelopes/LFOs\"/\"Volume\"/\"LFO wave shape\""}})["knobs"].toArray()[0].toObject();
		QCOMPARE(shape["type"].toString(), QString("int"));
		QCOMPARE(shape["max"].toInt(), 5);
		QCOMPARE(shape["options"].toArray().size(), 6);
		QCOMPARE(shape["options"].toArray()[0].toString(), QString("sine"));
	}

	void setParamTakesTheNameOfANumber()
	{
		auto* track = addPluginTrack("lb302");
		if (!track) { QSKIP("LB302 did not load"); }
		const auto waveform = QString("%1/knobs/\"LB302\"/\"Waveform\"").arg(ok("list_tracks")["tracks"].toArray()[0].toObject()["path"].toString());
		auto knob = ok("list_params", {{"target", waveform}})["knobs"].toArray()[0].toObject();
		QCOMPARE(knob["type"].toString(), QString("int"));
		QCOMPARE(knob["options"].toArray().size(), knob["max"].toInt() + 1);
		QCOMPARE(knob["options"].toArray()[0].toString(), QString("saw"));

		knob = ok("set_param", {{"knob", waveform}, {"value", "SINE"}});
		QCOMPARE(knob["value"].toInt(), 5);
		knob = ok("set_param", {{"knob", waveform}, {"value", 2}});
		QCOMPARE(knob["value"].toInt(), 2);

		const auto error = fail("set_param", {{"knob", waveform}, {"value", "wobble"}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data["reason"].toString(), QString("unknown_option"));
		QCOMPARE(error.data["options"].toArray(), knob["options"].toArray());
		QCOMPARE(ok("list_params", {{"target", waveform}})["knobs"].toArray()[0].toObject()["value"].toInt(), 2);

		// A knob with no names takes no name
		const auto noNames = fail("set_param", {{"knob", "tracks/0/knobs/\"Volume\""}, {"value", "loud"}});
		QCOMPARE(noNames.data["reason"].toString(), QString("bad_value"));
	}

	void singleStreamedInstrumentMarksUnusedKnobs()
	{
		auto* track = addPluginTrack("lb302");
		if (!track) { QSKIP("LB302 did not load"); }
		const auto path = ok("list_tracks")["tracks"].toArray()[0].toObject()["path"].toString();
		const auto envelopes = path + "/knobs/\"Envelopes/LFOs\"";

		const auto groups = ok("list_params", {{"target", path}})["groups"].toArray();
		QVERIFY(findByName(groups, "Envelopes/LFOs")["description"].toString().contains("step notes"));

		const auto knobs = ok("list_params", {{"target", envelopes}})["knobs"].toArray();
		const auto knobAt = [&](const QString& knobPath) {
			for (const auto& knob : knobs)
			{
				if (knob.toObject()["path"].toString() == envelopes + "/" + knobPath) { return knob.toObject(); }
			}
			[&] { QFAIL(qPrintable("No knob " + knobPath)); }();
			return QJsonObject{};
		};
		const auto attack = knobAt("\"Volume\"/\"Env attack\"");
		QVERIFY(!attack.contains("unused"));
		QVERIFY(attack["description"].toString().contains("step notes"));
		QCOMPARE(attack["time_ms"].toDouble(), 0.0);
		QCOMPARE(knobAt("\"Volume\"/\"Env release\"")["unused"].toBool(), true);
		QCOMPARE(knobAt("\"Volume\"/\"LFO frequency\"")["unused"].toBool(), true);
		QCOMPARE(knobAt("\"Filter enabled\"")["unused"].toBool(), true);
		QCOMPARE(knobAt("\"Cutoff frequency\"#1")["unused"].toBool(), true);
		const auto cutoffAmount = knobAt("\"Cutoff frequency\"#0/\"Env mod amount\"");
		QVERIFY(!cutoffAmount.contains("unused"));
		QVERIFY(cutoffAmount["description"].toString().contains("step notes"));
		QCOMPARE(knobAt("\"Volume\"/\"Env mod amount\"")["unused"].toBool(), true);

		const auto lb302 = ok("list_params", {{"target", path + "/knobs/\"LB302\""}})["knobs"].toArray();
		QCOMPARE(findByName(lb302, "Accent")["unused"].toBool(), true);
		QVERIFY(!findByName(lb302, "Slide").contains("unused"));

		// TripleOscillator uses its envelopes, so it has no such marks
		auto* triple = addInstrumentTrack("Lead");
		if (!hasTripleOscillator(triple)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto lead = allKnobs("tracks/\"Lead\"");
		auto unused = QStringList{};
		for (const auto& knob : lead)
		{
			if (knob.toObject()["unused"].toBool()) { unused << knob.toObject()["path"].toString(); }
			QVERIFY(!knob.toObject()["description"].toString().contains("step notes"));
		}
		QCOMPARE(unused, QStringList{"tracks/\"Lead\"/knobs/\"TripleOscillator\"/\"Modulation type 3\""});
		const auto leadGroups = ok("list_params", {{"target", "tracks/\"Lead\""}})["groups"].toArray();
		QVERIFY(!findByName(leadGroups, "Envelopes/LFOs")["description"].toString().contains("step notes"));
		QVERIFY(findByName(leadGroups, "Chords")["description"].toString().contains("\"Chords enabled\""));
	}

	void knobsWithNoNameGetASocketName()
	{
		addInstrumentTrack("Bass");
		const auto filter = ok("set_param", {{"knob", "tracks/\"Bass\"/knobs/\"Envelopes/LFOs\"/\"Filter enabled\""},
			{"value", true}});
		QCOMPARE(filter["name"].toString(), QString("Filter enabled"));
		QCOMPARE(filter["value"].toBool(), true);
		QVERIFY(!filter["path"].toString().contains('#'));
		ok("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Chords\"/\"Chords enabled\""}});

		QVERIFY(isSocketName("String 3 octave"));
		QVERIFY(!isSocketName("String 3"));

		// The old path with "" stops working
		const auto old = fail("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Chords\"/\"\""}});
		QCOMPARE(old.data["reason"].toString(), QString("path_not_found"));
	}

	void knobsThatAreNeverUsefulAreLeftOut()
	{
		auto* track = addInstrumentTrack("Bass");
		const auto knobs = allKnobs("tracks/\"Bass\"");
		for (const auto* name : {"Numerator", "Denominator", "Input controller", "Output controller"})
		{
			for (const auto& knob : knobs) { QVERIFY2(!knob.toObject()["path"].toString().contains(name), name); }
		}

		// Automation from the GUI on such a knob gives a target with no handle and no path
		AutomatableModel* numerator = nullptr;
		for (auto* model : track->findChildren<AutomatableModel*>())
		{
			if (model->displayName() == "Numerator") { numerator = model; break; }
		}
		QVERIFY(numerator);
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		clip->addObject(numerator);
		const auto targets = ok("get_automation", {{"clip", "tracks/\"Auto\"/clips/0"}})["targets"].toArray();
		QCOMPARE(targets.size(), 1);
		QVERIFY(targets[0]["handle"].isNull());
		QVERIFY(targets[0]["path"].isNull());
	}

	void automationTargetsGiveTheKnobData()
	{
		addInstrumentTrack("Bass");
		addAutomationClip(addAutomationTrack("Auto"), 0);
		const auto result = ok("set_automation_targets", {{"clip", "tracks/1/clips/0"},
			{"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Envelopes/LFOs\"/\"Volume\"/\"Env attack\""}}});
		const auto target = result["targets"].toArray()[0].toObject();
		QCOMPARE(target["time_ms"].toDouble(), 0.0);
		QCOMPARE(target["description"].toString(), QString("Time = 5 s x value^2."));
		addAutomationClip(Engine::getSong()->tracks()[1], 192);
		const auto pitch = ok("set_automation_targets", {{"clip", "tracks/1/clips/1"},
			{"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Pitch\""}}})["targets"].toArray()[0].toObject();
		QCOMPARE(pitch["unit"].toString(), QString("cents"));
	}

	void effectKnobsGiveTheirUnit()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		const auto effect = addEffect("mixer/0", "compressor");
		const auto knobs = allKnobs(effect["path"].toString());
		QCOMPARE(findByName(knobs, "Threshold")["unit"].toString(), QString("dB"));
		QCOMPARE(findByName(knobs, "Attack")["unit"].toString(), QString("ms"));
		QVERIFY(!findByName(knobs, "Ratio").contains("unit"));
		QVERIFY(findByName(knobs, "Ratio")["description"].toString().contains(":1"));
		QCOMPARE(findByName(knobs, "Stereo Link")["options"].toArray().size(), 5);
	}

	void setParamTurnsTheArpeggioOn()
	{
		auto* track = addInstrumentTrack("Bass");
		Engine::projectJournal()->clearJournal();
		const auto path = QString("tracks/\"Bass\"/knobs/\"Arpeggio\"/\"Arpeggio enabled\"");
		const auto knob = ok("set_param", {{"knob", path}, {"value", true}});
		QCOMPARE(knob["name"].toString(), QString("Arpeggio enabled"));
		QCOMPARE(knob["path"].toString(), path);
		QVERIFY(track->isArpeggioEnabled());

		ok("undo");
		QVERIFY(!track->isArpeggioEnabled());
		ok("redo");
		QVERIFY(track->isArpeggioEnabled());

		const auto groups = ok("list_params", {{"target", "tracks/\"Bass\""}})["groups"].toArray();
		const auto description = findByName(groups, "Arpeggio")["description"].toString();
		QVERIFY(description.contains("\"Arpeggio enabled\""));
		QVERIFY(!description.contains("GUI"));
	}

	void automationTakesTheArpeggioSwitch()
	{
		addInstrumentTrack("Bass");
		addAutomationClip(addAutomationTrack("Auto"), 0);
		const auto path = QString("tracks/\"Bass\"/knobs/\"Arpeggio\"/\"Arpeggio enabled\"");
		const auto result = ok("set_automation_targets", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{path}}});
		const auto target = result["targets"].toArray()[0].toObject();
		QVERIFY(target["handle"].isString());
		QCOMPARE(target["path"].toString(), path);
		const auto targets = ok("get_automation", {{"clip", "tracks/1/clips/0"}})["targets"].toArray();
		QCOMPARE(targets[0]["path"].toString(), path);
	}

	void eachWavetableSwitchChangesItsOwnOscillator()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }

		// The wavetable switch of each oscillator, found by the volume knob next to it
		auto switches = std::map<int, BoolModel*>{};
		for (auto* model : track->instrument()->findChildren<BoolModel*>())
		{
			if (!model->displayName().isEmpty()) { continue; }
			for (auto* sibling : model->parent()->findChildren<AutomatableModel*>(QString{}, Qt::FindDirectChildrenOnly))
			{
				const auto match = QRegularExpression("^Osc (\\d) volume$").match(sibling->displayName());
				if (match.hasMatch()) { switches[match.captured(1).toInt()] = model; }
			}
		}
		QCOMPARE(switches.size(), std::size_t{3});

		const auto knobs = allKnobs("tracks/\"Bass\"");
		for (auto n = 1; n <= 3; ++n)
		{
			const auto path = QString("tracks/\"Bass\"/knobs/\"TripleOscillator\"/\"Osc %1 wavetable enabled\"").arg(n);
			const auto listed = ok("list_params", {{"target", path}})["knobs"].toArray()[0].toObject();
			QCOMPARE(listed["path"].toString(), path);
			QVERIFY(listed["description"].toString().contains("aliasing"));

			const auto knob = ok("set_param", {{"knob", path}, {"value", false}});
			QCOMPARE(knob["value"].toBool(), false);
			for (const auto& [m, model] : switches)
			{
				QVERIFY2(model->value() == (m != n), qPrintable(QString("Osc %1 after %2").arg(m).arg(path)));
			}
			ok("set_param", {{"knob", path}, {"value", true}});
		}
	}

	void savedSwitchValuesLoadAgain()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		ok("set_param", {{"knob", "tracks/\"Bass\"/knobs/\"Arpeggio\"/\"Arpeggio enabled\""}, {"value", true}});
		ok("set_param", {{"knob", "tracks/\"Bass\"/knobs/\"TripleOscillator\"/\"Osc 2 wavetable enabled\""},
			{"value", false}});

		// The XML is the same as before the switches had a parent
		const auto xml = savedXml(track);
		QVERIFY(xml.contains("arp-enabled=\"1\""));
		QVERIFY(xml.contains("useWaveTable1=\"1\""));
		QVERIFY(xml.contains("useWaveTable2=\"0\""));
		QVERIFY(xml.contains("useWaveTable3=\"1\""));

		auto doc = QDomDocument{};
		doc.setContent(xml);
		auto* copy = addInstrumentTrack("Copy");
		copy->restoreState(doc.documentElement().firstChildElement());
		QVERIFY(copy->isArpeggioEnabled());
		const auto copyPath = ok("list_tracks")["tracks"].toArray()[1].toObject()["path"].toString();
		const auto oscillator = copyPath + "/knobs/\"TripleOscillator\"/\"Osc %1 wavetable enabled\"";
		auto values = QList<bool>{};
		for (auto n = 1; n <= 3; ++n)
		{
			values << ok("list_params", {{"target", oscillator.arg(n)}})["knobs"].toArray()[0].toObject()["value"].toBool();
		}
		QCOMPARE(values, (QList<bool>{true, false, true}));
	}

	void listMixerChannels()
	{
		auto* mixer = Engine::mixer();
		mixer->mixerChannel(0)->m_name = "Master";
		const auto drums = mixer->createChannel();
		mixer->mixerChannel(drums)->m_name = "Drums";
		mixer->mixerChannel(drums)->m_volumeModel.setValue(0.5f);
		mixer->mixerChannel(drums)->m_muteModel.setValue(true);
		auto* kick = addInstrumentTrack("Kick");
		kick->mixerChannelModel()->setValue(drums);
		Track::create(Track::Type::Sample, Engine::getSong())->setName("Loop");
		Engine::projectJournal()->clearJournal();

		const auto channels = ok("list_mixer_channels")["channels"].toArray();
		QCOMPARE(channels.size(), 2);
		const auto master = channels[0].toObject();
		QCOMPARE(master["path"].toString(), QString("mixer/0"));
		QCOMPARE(master["index"].toInt(), 0);
		QCOMPARE(master["name"].toString(), QString("Master"));
		QVERIFY(master["sends"].toArray().isEmpty());
		// The sample track "Loop" is on the master
		QCOMPARE(master["tracks"].toArray().size(), 1);
		QCOMPARE(master["tracks"].toArray()[0].toObject()["path"].toString(), QString("tracks/\"Loop\""));

		const auto entry = channels[1].toObject();
		QCOMPARE(entry["handle"].toString(),
			QString("%1:channel:%2").arg(m_api->gen()).arg(mixer->mixerChannel(drums)->m_volumeModel.id()));
		QCOMPARE(entry["path"].toString(), QString("mixer/\"Drums\""));
		QCOMPARE(entry["index"].toInt(), 1);
		QCOMPARE(entry["volume"].toDouble(), 0.5);
		QVERIFY(entry["muted"].toBool());
		QVERIFY(!entry["solo"].toBool());
		QVERIFY(!entry["effects_enabled"].toBool());
		QCOMPARE(entry["effect_count"].toInt(), 0);
		const auto send = entry["sends"].toArray()[0].toObject();
		QCOMPARE(send["path"].toString(), QString("mixer/\"Drums\"/sends/0"));
		QCOMPARE(send["to"].toString(), QString("mixer/0"));
		QCOMPARE(send["to_index"].toInt(), 0);
		QCOMPARE(send["amount"].toDouble(), 1.0);
		QCOMPARE(send["handle"].toString(), QString("%1:knob:%2").arg(m_api->gen())
			.arg(mixer->channelSendModel(drums, 0)->id()));
		QCOMPARE(entry["tracks"].toArray().size(), 1);
		QCOMPARE(entry["tracks"].toArray()[0].toObject()["path"].toString(), QString("tracks/\"Kick\""));

		// One channel, by path or by handle
		for (const auto& address : {QJsonValue{"mixer/1"}, entry["handle"]})
		{
			const auto one = ok("list_mixer_channels", {{"channel", address}})["channels"].toArray();
			QCOMPARE(one.size(), 1);
			QCOMPARE(one[0].toObject()["path"].toString(), QString("mixer/\"Drums\""));
		}
		QCOMPARE(fail("list_mixer_channels", {{"channel", "tracks/\"Kick\""}}).data["reason"].toString(),
			QString("wrong_object"));
		QCOMPARE(fail("list_mixer_channels", {{"channel", "mixer/7"}}).data["reason"].toString(),
			QString("path_not_found"));
	}

	//! Makes channels "Drums" (1) and "Reverb" (2). Drums sends to Reverb at 0.4 and to the master.
	void drumsAndReverb()
	{
		auto* mixer = Engine::mixer();
		mixer->mixerChannel(mixer->createChannel())->m_name = "Drums";
		mixer->mixerChannel(mixer->createChannel())->m_name = "Reverb";
		mixer->createChannelSend(1, 2, 0.4f);
		Engine::projectJournal()->clearJournal();
	}

	void channelKnobsAndSends()
	{
		drumsAndReverb();
		auto* mixer = Engine::mixer();
		const auto summary = ok("list_params", {{"target", "mixer/\"Drums\""}});
		auto paths = QStringList{};
		auto names = QStringList{};
		for (const auto& knob : summary["knobs"].toArray())
		{
			paths << knob.toObject()["path"].toString();
			names << knob.toObject()["name"].toString();
		}
		QCOMPARE(paths, (QStringList{"mixer/\"Drums\"/knobs/\"Volume\"", "mixer/\"Drums\"/knobs/\"Mute\"",
			"mixer/\"Drums\"/knobs/\"Solo\"", "mixer/\"Drums\"/knobs/\"Effects enabled\"",
			"mixer/\"Drums\"/sends/0", "mixer/\"Drums\"/sends/\"Reverb\""}));
		QCOMPARE(names.mid(4), (QStringList{"Send to Master", "Send to Reverb"}));
		QVERIFY(summary["groups"].toArray().isEmpty());

		// Each knob resolves by its path and by its handle to the same entry
		for (const auto& item : summary["knobs"].toArray())
		{
			const auto knob = item.toObject();
			for (const auto* key : {"path", "handle"})
			{
				const auto found = ok("list_params", {{"target", knob[key]}})["knobs"].toArray()[0].toObject();
				QCOMPARE(found["handle"], knob["handle"]);
				QCOMPARE(found["path"], knob["path"]);
			}
		}

		// A send takes the name or the number of the receiving channel
		ok("set_param", {{"knob", "mixer/1/sends/2"}, {"value", 0.25}});
		QCOMPARE(mixer->channelSendModel(1, 2)->value(), 0.25f);
		ok("set_param", {{"knob", "mixer/\"Drums\"/knobs/\"Volume\""}, {"value", 1.5}});
		QCOMPARE(mixer->mixerChannel(1)->m_volumeModel.value(), 1.5f);
		ok("set_param", {{"knob", "mixer/1/knobs/\"Mute\""}, {"value", true}});
		QVERIFY(mixer->mixerChannel(1)->m_muteModel.value());
		// Each knob edit is one undo step
		ok("undo");
		ok("undo");
		ok("undo");
		QCOMPARE(mixer->channelSendModel(1, 2)->value(), 0.4f);
		QVERIFY(!Engine::projectJournal()->canUndo());

		// The fixed names stay correct after a rename
		mixer->mixerChannel(1)->m_name = "Beats";
		QCOMPARE(ok("list_params", {{"target", paths[0].replace("Drums", "Beats")}})["knobs"].toArray()[0]
			.toObject()["name"].toString(), QString("Volume"));

		const auto reason = [&](const QString& address) {
			return fail("list_params", {{"target", address}}).data["reason"].toString();
		};
		QCOMPARE(reason("mixer/0/sends/1"), QString("path_not_found"));
		QCOMPARE(reason("mixer/2/sends/\"Master\"#1"), QString("bad_address"));
		QCOMPARE(reason("mixer/2/sends"), QString("bad_address"));
		QCOMPARE(reason("mixer/1/sends/0/knobs"), QString("bad_address"));
		QCOMPARE(fail("set_param", {{"knob", "mixer/1"}, {"value", 1}}).data["reason"].toString(),
			QString("wrong_object"));
	}

	//! The paths in changed_channels, and the muted value of each
	static QMap<QString, bool> changedMutes(const QJsonObject& result)
	{
		auto out = QMap<QString, bool>{};
		for (const auto& item : result["changed_channels"].toArray())
		{
			out[item.toObject()["path"].toString()] = item.toObject()["muted"].toBool();
		}
		return out;
	}

	void soloGivesChangedChannels()
	{
		drumsAndReverb();
		auto* mixer = Engine::mixer();
		mixer->mixerChannel(mixer->createChannel())->m_name = "Bass";
		Engine::projectJournal()->clearJournal();
		const auto muted = [mixer](int index) { return mixer->mixerChannel(index)->m_muteModel.value(); };

		// Drums sends to Reverb, so Reverb stays on
		const auto drums = ok("set_param", {{"knob", "mixer/\"Drums\"/knobs/\"Solo\""}, {"value", true}});
		QCOMPARE(changedMutes(drums), (QMap<QString, bool>{{"mixer/\"Bass\"", true}}));
		QVERIFY(!muted(1) && !muted(2) && muted(3));
		QCOMPARE(drums["changed_channels"].toArray()[0].toObject()["solo"].toBool(), false);

		// A change of solo turns the old solo off
		const auto bass = ok("set_param", {{"knob", "mixer/3/knobs/\"Solo\""}, {"value", true}});
		// The solo channel itself is not in the list
		QCOMPARE(changedMutes(bass), (QMap<QString, bool>{{"mixer/\"Drums\"", true}, {"mixer/\"Reverb\"", true}}));
		QVERIFY(!mixer->mixerChannel(1)->m_soloModel.value());

		// Solo off unmutes the others. The same value changes nothing.
		const auto off = ok("set_param", {{"knob", "mixer/3/knobs/\"Solo\""}, {"value", false}});
		QCOMPARE(changedMutes(off), (QMap<QString, bool>{{"mixer/\"Drums\"", false}, {"mixer/\"Reverb\"", false}}));
		QVERIFY(ok("set_param", {{"knob", "mixer/3/knobs/\"Solo\""}, {"value", false}})["changed_channels"]
			.toArray().isEmpty());
		// Other knobs have no changed_channels
		QVERIFY(!ok("set_param", {{"knob", "mixer/3/knobs/\"Mute\""}, {"value", false}}).contains("changed_channels"));

		// Each solo edit is one undo step, and undo and redo also set the mutes
		QCOMPARE(undoAll(), 3);
		QVERIFY(!muted(1) && !muted(2) && !muted(3));
		// The change of solo from Drums to Bass has no clean undo (a known limit), so start again
		Engine::projectJournal()->clearJournal();
		ok("set_param", {{"knob", "mixer/1/knobs/\"Solo\""}, {"value", true}});
		ok("undo");
		QVERIFY(!muted(3));
		ok("redo");
		QVERIFY(mixer->mixerChannel(1)->m_soloModel.value());
		QVERIFY(!muted(1) && !muted(2) && muted(3));
		ok("undo");
		QVERIFY(!muted(3));
	}

	void addAndRenameMixerChannel()
	{
		QTemporaryDir dir;
		ok("save_project", {{"path", dir.filePath("song.mmp")}});
		QVERIFY(!Engine::getSong()->isModified());
		const auto added = ok("add_mixer_channel");
		QCOMPARE(added["index"].toInt(), 1);
		QCOMPARE(added["name"].toString(), QString("Channel 1"));
		QCOMPARE(added["path"].toString(), QString("mixer/\"Channel 1\""));
		QCOMPARE(added["sends"].toArray().size(), 1);
		QCOMPARE(added["sends"].toArray()[0].toObject()["to_index"].toInt(), 0);
		QCOMPARE(added["sends"].toArray()[0].toObject()["amount"].toDouble(), 1.0);
		QVERIFY(Engine::getSong()->isModified());

		const auto named = ok("add_mixer_channel", {{"name", "Drums"}});
		QCOMPARE(named["path"].toString(), QString("mixer/\"Drums\""));
		QCOMPARE(Engine::mixer()->numChannels(), 3);

		// A repeated name is allowed. Then the paths use the numbers.
		const auto renamed = ok("rename_mixer_channel", {{"channel", added["handle"]}, {"name", "Drums"}});
		QCOMPARE(renamed["old_name"].toString(), QString("Channel 1"));
		QCOMPARE(renamed["name"].toString(), QString("Drums"));
		QCOMPARE(renamed["path"].toString(), QString("mixer/1"));
		QCOMPARE(fail("list_mixer_channels", {{"channel", "mixer/\"Drums\""}}).data["reason"].toString(),
			QString("ambiguous_path"));

		// The master can be renamed, and stays mixer/0
		const auto master = ok("rename_mixer_channel", {{"channel", "mixer/0"}, {"name", "Main"}});
		QCOMPARE(master["path"].toString(), QString("mixer/0"));
		QCOMPARE(Engine::mixer()->mixerChannel(0)->m_name, QString("Main"));

		for (const auto& name : {QJsonValue{""}, QJsonValue{"  "}})
		{
			QCOMPARE(fail("rename_mixer_channel", {{"channel", "mixer/1"}, {"name", name}}).data["reason"].toString(),
				QString("bad_value"));
			QCOMPARE(fail("add_mixer_channel", {{"name", name}}).data["reason"].toString(), QString("bad_value"));
		}
		QCOMPARE(fail("rename_mixer_channel", {{"channel", "tracks/0"}, {"name", "X"}}).data["reason"].toString(),
			QString("path_not_found"));

		// Channel edits cannot be undone and leave no undo steps
		QVERIFY(!Engine::projectJournal()->canUndo());

		// While a channel is solo, a new channel is muted, as in LMMS
		ok("set_param", {{"knob", "mixer/2/knobs/\"Solo\""}, {"value", true}});
		QVERIFY(ok("add_mixer_channel")["muted"].toBool());
	}

	//! The paths of the channels in mixer order
	QStringList channelPaths()
	{
		auto out = QStringList{};
		for (const auto& item : ok("list_mixer_channels")["channels"].toArray())
		{
			out << item.toObject()["path"].toString();
		}
		return out;
	}

	//! Makes the channels Drums, Reverb and Bass, a track "Kick" on Drums, and an
	//! automation clip that controls the "Mixer channel" knob of Kick. Gives the clip.
	AutomationClip* channelsWithTrackAndAutomation()
	{
		drumsAndReverb();
		Engine::mixer()->mixerChannel(Engine::mixer()->createChannel())->m_name = "Bass";
		auto* kick = addInstrumentTrack("Kick");
		kick->mixerChannelModel()->setValue(1);
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		clip->addObject(kick->mixerChannelModel());
		Engine::projectJournal()->clearJournal();
		return clip;
	}

	void moveMixerChannel()
	{
		auto* clip = channelsWithTrackAndAutomation();
		auto* kick = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto drums = ok("list_mixer_channels", {{"channel", "mixer/1"}})["channels"].toArray()[0].toObject();

		// To the last place. The track follows its channel, and the automation is reported.
		const auto moved = ok("move_mixer_channel", {{"channel", "mixer/\"Drums\""}, {"position", 3}});
		QCOMPARE(moved["index"].toInt(), 3);
		QCOMPARE(moved["handle"], drums["handle"]);
		QCOMPARE(channelPaths(), (QStringList{"mixer/0", "mixer/\"Reverb\"", "mixer/\"Bass\"", "mixer/\"Drums\""}));
		QCOMPARE(kick->mixerChannelModel()->value(), 3);
		const auto check = moved["automation_to_check"].toArray();
		QCOMPARE(check.size(), 1);
		QCOMPARE(check[0].toObject()["handle"].toString(), QString("%1:clip:%2").arg(m_api->gen()).arg(clip->id()));
		QCOMPARE(check[0].toObject()["path"].toString(), QString("tracks/\"Auto\"/clips/0"));
		// The send of Drums to Reverb stays
		QCOMPARE(Engine::mixer()->channelSendModel(3, 1)->value(), 0.4f);

		// To the first place, and to the same place
		QCOMPARE(ok("move_mixer_channel", {{"channel", drums["handle"]}, {"position", 1}})["index"].toInt(), 1);
		QCOMPARE(channelPaths(), (QStringList{"mixer/0", "mixer/\"Drums\"", "mixer/\"Reverb\"", "mixer/\"Bass\""}));
		QCOMPARE(kick->mixerChannelModel()->value(), 1);
		QCOMPARE(ok("move_mixer_channel", {{"channel", "mixer/1"}, {"position", 1}})["index"].toInt(), 1);
		QVERIFY(!Engine::projectJournal()->canUndo());

		const auto reason = [&](const QString& channel, const QJsonValue& position) {
			return fail("move_mixer_channel", {{"channel", channel}, {"position", position}}).data["reason"].toString();
		};
		QCOMPARE(reason("mixer/1", 0), QString("out_of_range"));
		QCOMPARE(reason("mixer/1", 4), QString("out_of_range"));
		QCOMPARE(reason("mixer/1", 1.5), QString("not_whole"));
		QCOMPARE(reason("mixer/0", 1), QString("master_channel"));
		QCOMPARE(reason("tracks/\"Kick\"", 1), QString("wrong_object"));
		QCOMPARE(channelPaths(), (QStringList{"mixer/0", "mixer/\"Drums\"", "mixer/\"Reverb\"", "mixer/\"Bass\""}));

		// automation_to_check is always there
		clip->clearObjects();
		QVERIFY(ok("move_mixer_channel", {{"channel", "mixer/1"}, {"position", 2}})["automation_to_check"]
			.toArray().isEmpty());
	}

	void removeMixerChannel()
	{
		// Drums (1), Reverb (2), Bass (3). Kick is on Drums, Pad on Bass.
		auto* clip = channelsWithTrackAndAutomation();
		auto* mixer = Engine::mixer();
		auto* kick = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		auto* pad = addInstrumentTrack("Pad");
		pad->mixerChannelModel()->setValue(3);
		// Bass sends only to Drums. Synth (4) sends to Drums and to the master.
		mixer->deleteChannelSend(3, 0);
		mixer->createChannelSend(3, 1, 0.7f);
		mixer->mixerChannel(mixer->createChannel())->m_name = "Synth";
		mixer->createChannelSend(4, 1, 0.5f);
		// Drums is solo
		ok("set_param", {{"knob", "mixer/1/knobs/\"Solo\""}, {"value", true}});
		Engine::projectJournal()->clearJournal();
		const auto drums = ok("list_mixer_channels", {{"channel", "mixer/1"}})["channels"].toArray()[0].toObject();

		const auto result = ok("remove_mixer_channel", {{"channel", "mixer/\"Drums\""}});
		QCOMPARE(result["removed"].toObject()["handle"], drums["handle"]);
		QCOMPARE(result["removed"].toObject()["name"].toString(), QString("Drums"));
		QCOMPARE(result["removed"].toObject()["index"].toInt(), 1);
		const auto toMaster = result["tracks_to_master"].toArray();
		QCOMPARE(toMaster.size(), 1);
		QCOMPARE(toMaster[0].toObject()["path"].toString(), QString("tracks/\"Kick\""));
		const auto channelsToMaster = result["channels_to_master"].toArray();
		QCOMPARE(channelsToMaster.size(), 1);
		QCOMPARE(channelsToMaster[0].toObject()["path"].toString(), QString("mixer/\"Bass\""));
		QCOMPARE(result["automation_to_check"].toArray()[0].toObject()["handle"].toString(),
			QString("%1:clip:%2").arg(m_api->gen()).arg(clip->id()));

		QCOMPARE(channelPaths(), (QStringList{"mixer/0", "mixer/\"Reverb\"", "mixer/\"Bass\"", "mixer/\"Synth\""}));
		QCOMPARE(kick->mixerChannelModel()->value(), 0);
		QCOMPARE(pad->mixerChannelModel()->value(), 2);
		// Bass had no other send, so it goes to the master with the old amount
		QCOMPARE(mixer->channelSendModel(2, 0)->value(), 0.7f);
		QCOMPARE(mixer->mixerChannel(2)->m_sends.size(), std::size_t{1});
		QCOMPARE(mixer->mixerChannel(1)->m_sends.size(), std::size_t{1});
		QCOMPARE(mixer->mixerChannel(3)->m_sends.size(), std::size_t{1});
		QCOMPARE(mixer->channelSendModel(3, 0)->value(), 1.0f);
		// The solo went off before the removal, so the other channels are not muted
		QVERIFY(!mixer->mixerChannel(1)->m_muteModel.value());
		QVERIFY(!mixer->mixerChannel(2)->m_muteModel.value());
		ok("set_param", {{"knob", "mixer/2/knobs/\"Solo\""}, {"value", true}});
		QVERIFY(mixer->mixerChannel(1)->m_muteModel.value());
		ok("set_param", {{"knob", "mixer/2/knobs/\"Solo\""}, {"value", false}});
		Engine::projectJournal()->clearJournal();

		// No undo step. The handle of the channel is stale.
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(fail("list_mixer_channels", {{"channel", drums["handle"]}}).data["reason"].toString(),
			QString("not_found"));
		QCOMPARE(fail("remove_mixer_channel", {{"channel", "mixer/0"}}).data["reason"].toString(),
			QString("master_channel"));

		// A channel with no tracks and no senders
		const auto empty = ok("remove_mixer_channel", {{"channel", "mixer/1"}});
		QVERIFY(empty["tracks_to_master"].toArray().isEmpty());
		QVERIFY(empty["channels_to_master"].toArray().isEmpty());
		QCOMPARE(channelPaths(), (QStringList{"mixer/0", "mixer/\"Bass\"", "mixer/\"Synth\""}));
	}

	//! The receiving channel numbers and amounts of the sends of a channel
	static QMap<int, float> sendsOf(int index)
	{
		auto out = QMap<int, float>{};
		for (auto* route : Engine::mixer()->mixerChannel(index)->m_sends)
		{
			out[route->receiverIndex()] = route->amount()->value();
		}
		return out;
	}

	void addAndRemoveSends()
	{
		// Drums (1) sends to Reverb (2) at 0.4 and to the master. Bass (3) sends to the master.
		drumsAndReverb();
		Engine::mixer()->mixerChannel(Engine::mixer()->createChannel())->m_name = "Bass";
		Engine::projectJournal()->clearJournal();

		// A new send, with the default amount
		const auto added = ok("add_send", {{"from", "mixer/\"Drums\""}, {"to", "mixer/\"Bass\""}});
		QCOMPARE(added["path"].toString(), QString("mixer/\"Drums\""));
		QCOMPARE(added["sends"].toArray().size(), 3);
		QVERIFY(added["removed_sends"].toArray().isEmpty());
		QCOMPARE(sendsOf(1), (QMap<int, float>{{0, 1.f}, {2, 0.4f}, {3, 1.f}}));

		// A send that exists needs replace
		const auto exists = fail("add_send", {{"from", "mixer/1"}, {"to", "mixer/2"}, {"amount", 0.5}});
		QCOMPARE(exists.data["reason"].toString(), QString("send_exists"));
		QVERIFY(exists.message.contains("set_param"));

		// replace with a send that exists: the send stays and gets the amount, the others go
		const auto replaced = ok("add_send", {{"from", "mixer/1"}, {"to", "mixer/2"}, {"amount", 0.8},
			{"replace", true}});
		QCOMPARE(sendsOf(1), (QMap<int, float>{{2, 0.8f}}));
		const auto removedSends = replaced["removed_sends"].toArray();
		QCOMPARE(removedSends.size(), 2);
		QCOMPARE(removedSends[0].toObject(), (QJsonObject{{"to", "mixer/0"}, {"to_index", 0}, {"amount", 1.0}}));
		QCOMPARE(removedSends[1].toObject()["to"].toString(), QString("mixer/\"Bass\""));

		// replace with no send: the new send is the only one
		ok("add_send", {{"from", "mixer/3"}, {"to", "mixer/2"}, {"amount", 0.3}, {"replace", true}});
		QCOMPARE(sendsOf(3), (QMap<int, float>{{2, 0.3f}}));

		// Remove a send. The last send can be removed.
		const auto removed = ok("remove_send", {{"from", "mixer/3"}, {"to", "mixer/\"Reverb\""}});
		QCOMPARE(removed["removed_sends"].toArray()[0].toObject(),
			(QJsonObject{{"to", "mixer/\"Reverb\""}, {"to_index", 2}, {"amount", 0.3}}));
		QVERIFY(removed["sends"].toArray().isEmpty());
		QVERIFY(sendsOf(3).isEmpty());
		QVERIFY(!Engine::projectJournal()->canUndo());

		const auto reason = [&](const QString& method, const QJsonObject& params) {
			return fail(method, params).data["reason"].toString();
		};
		QCOMPARE(reason("add_send", {{"from", "mixer/2"}, {"to", "mixer/1"}}), QString("send_loop"));
		QCOMPARE(reason("add_send", {{"from", "mixer/2"}, {"to", "mixer/2"}}), QString("send_loop"));
		QCOMPARE(reason("add_send", {{"from", "mixer/0"}, {"to", "mixer/2"}}), QString("master_channel"));
		QCOMPARE(reason("remove_send", {{"from", "mixer/0"}, {"to", "mixer/2"}}), QString("master_channel"));
		QCOMPARE(reason("remove_send", {{"from", "mixer/3"}, {"to", "mixer/2"}}), QString("send_not_found"));
		QCOMPARE(reason("add_send", {{"from", "mixer/3"}, {"to", "mixer/2"}, {"amount", 1.5}}), QString("out_of_range"));
		QCOMPARE(reason("add_send", {{"from", "mixer/3"}, {"to", "mixer/2"}, {"amount", -0.1}}), QString("out_of_range"));
		QCOMPARE(reason("add_send", {{"from", "mixer/3"}, {"to", "mixer/2"}, {"amount", "1"}}), QString("bad_value"));
		QCOMPARE(reason("add_send", {{"from", "mixer/3"}, {"to", "mixer/2"}, {"replace", 1}}), QString("bad_value"));
		QCOMPARE(reason("add_send", {{"from", "mixer/3"}, {"to", "tracks/0"}}), QString("path_not_found"));
		// The errors changed nothing
		QVERIFY(sendsOf(3).isEmpty());
		QCOMPARE(sendsOf(1), (QMap<int, float>{{2, 0.8f}}));
	}

	void putTrackOnChannelByAddress()
	{
		drumsAndReverb();
		auto* kick = addInstrumentTrack("Kick");
		Engine::projectJournal()->clearJournal();
		const auto knob = QString("tracks/\"Kick\"/knobs/\"Mixer channel\"");
		const auto reverb = ok("list_mixer_channels", {{"channel", "mixer/2"}})["channels"].toArray()[0].toObject();

		QCOMPARE(ok("set_param", {{"knob", knob}, {"value", "mixer/\"Drums\""}})["value"].toInt(), 1);
		QCOMPARE(ok("set_param", {{"knob", knob}, {"value", reverb["handle"]}})["value"].toInt(), 2);
		QCOMPARE(ok("set_param", {{"knob", knob}, {"value", 0}})["value"].toInt(), 0);
		QCOMPARE(kick->mixerChannelModel()->value(), 0);
		// Each assignment is one undo step
		ok("undo");
		QCOMPARE(kick->mixerChannelModel()->value(), 2);

		const auto reason = [&](const QJsonValue& value) {
			const auto error = fail("set_param", {{"knob", knob}, {"value", value}});
			[&] { QCOMPARE(error.data["param"].toString(), QString("value")); }();
			return error.data["reason"].toString();
		};
		QCOMPARE(reason("mixer/9"), QString("path_not_found"));
		QCOMPARE(reason("tracks/\"Kick\""), QString("wrong_object"));
		QCOMPARE(reason("Drums"), QString("bad_address"));
		QCOMPARE(reason(3), QString("out_of_range"));
		// Other int knobs do not take a string
		QCOMPARE(fail("set_param", {{"knob", "tracks/\"Kick\"/knobs/\"Volume\""}, {"value", "mixer/1"}}).data["reason"]
			.toString(), QString("bad_value"));
	}

	void automationOfChannelKnobsAndSends()
	{
		drumsAndReverb();
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		Engine::projectJournal()->clearJournal();
		ok("set_automation_targets", {{"clip", "tracks/\"Auto\"/clips/0"},
			{"add", QJsonArray{"mixer/\"Drums\"/sends/\"Reverb\""}}});
		QVERIFY(clip->objects()[0] == Engine::mixer()->channelSendModel(1, 2));

		// A link made in the GUI shows with its handle and path too
		clip->addObject(&Engine::mixer()->mixerChannel(2)->m_muteModel);
		const auto targets = ok("get_automation", {{"clip", "tracks/\"Auto\"/clips/0"}})["targets"].toArray();
		QCOMPARE(targets[0].toObject()["path"].toString(), QString("mixer/\"Drums\"/sends/\"Reverb\""));
		QCOMPARE(targets[1].toObject()["path"].toString(), QString("mixer/\"Reverb\"/knobs/\"Mute\""));
		for (const auto& target : targets) { QVERIFY(target.toObject()["handle"].isString()); }

		// The send path follows a rename of the receiving channel
		ok("rename_mixer_channel", {{"channel", "mixer/2"}, {"name", "Hall"}});
		QCOMPARE(ok("get_automation", {{"clip", "tracks/\"Auto\"/clips/0"}})["targets"].toArray()[0].toObject()["path"]
			.toString(), QString("mixer/\"Drums\"/sends/\"Hall\""));

		// The removal of a send unlinks it
		ok("remove_send", {{"from", "mixer/1"}, {"to", "mixer/2"}});
		QCOMPARE(ok("get_automation", {{"clip", "tracks/\"Auto\"/clips/0"}})["targets"].toArray().size(), 1);
	}

	// ---------------------------------------------------------------------
	// Peak Controller links
	// ---------------------------------------------------------------------

	//! Before the first sound the effect sleeps. The knob must have the value
	//! that "Base value" gives, not the minimum.
	void peakGivesBaseValueBeforeTheFirstSound()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto peak = addPeak("mixer/\"Drums\"");
		auto* volume = bass->volumeModel();
		linkInLmms(volume, peak.controller);
		// "Base value" 0.5 is the middle of 0 to 200
		QCOMPARE(settledValue(volume), 100.f);

		effectKnob(peak.effect, "Base value")->setValue(0.25f);
		QCOMPARE(settledValue(volume), 50.f);
	}

	//! A loud input with a negative amount pulls the knob down. Silence and a
	//! bypass give "Base value" again.
	void peakDucksAndComesBack()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto peak = addPeak("mixer/\"Drums\"");
		effectKnob(peak.effect, "Modulation amount")->setValue(-1.f);
		auto* volume = bass->volumeModel();
		linkInLmms(volume, peak.controller);

		feed(peak.effect, 0.4f, 4);
		const auto ducked = settledValue(volume);
		QVERIFY2(ducked < 30.f, qPrintable(QString::number(ducked)));

		feed(peak.effect, 0.f, 4);
		QCOMPARE(settledValue(volume), 100.f);

		feed(peak.effect, 0.4f, 4);
		QVERIFY(settledValue(volume) < 30.f);
		effectKnob(peak.effect, "Effect enabled")->setValue(false);
		QCOMPARE(settledValue(volume), 100.f);

		// The switch of the chain off: the effect does not run
		effectKnob(peak.effect, "Effect enabled")->setValue(true);
		feed(peak.effect, 0.4f, 4);
		QVERIFY(settledValue(volume) < 30.f);
		Engine::mixer()->mixerChannel(1)->m_fxChain.enabledModel()->setValue(false);
		QCOMPARE(settledValue(volume), 100.f);
	}

	//! "Attack" is read while the controller makes its value. A link from the
	//! controller to its own "Attack" must not make an endless recursion.
	void peakLinkedToItsOwnKnobsDoesNotRecurse()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		const auto peak = addPeak("mixer/\"Drums\"");
		auto* attack = effectKnob(peak.effect, "Attack");
		auto* base = effectKnob(peak.effect, "Base value");
		linkInLmms(attack, peak.controller);
		linkInLmms(base, peak.controller);
		Controller::triggerFrameCounter();
		feed(peak.effect, 0.4f, 2);
		settledValue(attack);
		settledValue(base);
	}

	//! Links and unlinks knobs of a track, an effect, a mixer channel and a send.
	//! After an unlink, each knob has the value that it had before the link.
	void setControllerTargetsLinksAndUnlinks()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		Engine::mixer()->createChannel();
		Engine::mixer()->mixerChannel(2)->m_name = "Hall";
		ok("add_send", {{"from", "mixer/\"Drums\""}, {"to", "mixer/\"Hall\""}, {"amount", 0.7}});
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto peak = addPeak("mixer/\"Drums\"");
		const auto amp = addEffect("tracks/\"Bass\"", "amplifier");
		ok("set_param", {{"knob", "tracks/\"Bass\"/knobs/\"Volume\""}, {"value", 80}});
		ok("set_param", {{"knob", "mixer/\"Hall\"/knobs/\"Volume\""}, {"value", 1.5}});
		const auto targets = QStringList{"tracks/\"Bass\"/knobs/\"Volume\"",
			amp["path"].toString() + "/knobs/\"Volume\"", "mixer/\"Hall\"/knobs/\"Volume\"",
			"mixer/\"Drums\"/sends/\"Hall\""};
		const auto before = std::vector<double>{80, 100, 1.5, 0.7};
		auto add = QJsonArray{};
		for (const auto& target : targets) { add.append(target); }

		// Start from an empty journal, so that a new step shows
		Engine::projectJournal()->clearJournal();
		QTemporaryDir dir;
		ok("save_project", {{"path", dir.filePath("song.mmp")}});
		QVERIFY(!Engine::getSong()->isModified());
		auto result = ok("set_controller_targets", {{"controller", "mixer/\"Drums\"/effects/\"Peak Controller\""},
			{"add", add}});
		QCOMPARE(result["controller"].toObject()["handle"].toString(), peak.handle);
		QCOMPARE(result["controller"].toObject()["path"].toString(),
			QString("mixer/\"Drums\"/effects/\"Peak Controller\""));
		QCOMPARE(result["linked"].toInt(), 4);
		QCOMPARE(result["unlinked"].toInt(), 0);
		QCOMPARE(result["replaced"].toArray().size(), 0);
		QCOMPARE(result["targets"].toArray().size(), 4);
		auto paths = QStringList{};
		for (const auto& target : result["targets"].toArray()) { paths << target.toObject()["path"].toString(); }
		paths.sort();
		auto sorted = targets;
		sorted.sort();
		// The targets are in the order of their paths
		QCOMPARE(paths, sorted);
		QVERIFY(Engine::getSong()->isModified());
		// No undo step
		QVERIFY(!Engine::projectJournal()->canUndo());

		// The knob shows its controller, and the effect shows its targets
		const auto knob = ok("list_params", {{"target", targets[0]}})["knobs"].toArray()[0].toObject();
		QVERIFY(knob["controlled"].toBool());
		const auto controller = knob["controller"].toObject();
		QCOMPARE(controller["kind"].toString(), QString("peak"));
		QCOMPARE(controller["name"].toString(), QString("Peak Controller"));
		QCOMPARE(controller["handle"].toString(), peak.handle);
		QCOMPARE(controller["path"].toString(), QString("mixer/\"Drums\"/effects/\"Peak Controller\""));
		const auto entry = ok("list_effects", {{"target", "mixer/\"Drums\""}})["effects"].toArray()[0].toObject();
		QCOMPARE(entry["targets"].toArray().size(), 4);
		// A target has the knob data, as a target of an automation clip has
		const auto last = entry["targets"].toArray()[3].toObject();
		QCOMPARE(last["path"].toString(), targets[0]);
		QCOMPARE(last["unit"], knob["unit"]);
		QCOMPARE(last["name"].toString(), bass->volumeModel()->fullDisplayName());
		// Other effects have no targets
		QVERIFY(!ok("list_effects", {{"target", "tracks/\"Bass\""}})["effects"].toArray()[0].toObject()
			.contains("targets"));

		// A knob that is already linked is no change
		result = ok("set_controller_targets", {{"controller", peak.handle}, {"add", QJsonArray{targets[0]}}});
		QCOMPARE(result["linked"].toInt(), 0);

		result = ok("set_controller_targets", {{"controller", peak.handle}, {"remove", add}});
		QCOMPARE(result["unlinked"].toInt(), 4);
		QCOMPARE(result["targets"].toArray().size(), 0);
		for (auto i = 0; i < targets.size(); ++i)
		{
			const auto knob = ok("list_params", {{"target", targets[i]}})["knobs"].toArray()[0].toObject();
			QVERIFY(!knob["controlled"].toBool());
			QVERIFY(!knob.contains("controller"));
			QCOMPARE(knob["value"].toDouble(), before[i]);
		}
	}

	//! The paths of the knobs that a Peak Controller controls
	QStringList peakTargets(const QString& peak)
	{
		auto paths = QStringList{};
		const auto entries = ok("list_effects", {{"target", peak.section("/effects/", 0, 0)}})["effects"].toArray();
		for (const auto& entry : entries)
		{
			if (entry.toObject()["handle"].toString() != peak && entry.toObject()["path"].toString() != peak) { continue; }
			for (const auto& target : entry.toObject()["targets"].toArray())
			{
				paths << target.toObject()["path"].toString();
			}
		}
		return paths;
	}

	void setControllerTargetsErrors()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		const auto peak = addPeak("mixer/\"Drums\"");
		const auto amp = addEffect("tracks/\"Bass\"", "amplifier");
		const auto other = addPeak("tracks/\"Bass\"");
		const auto peakPath = QString("mixer/\"Drums\"/effects/\"Peak Controller\"");
		const auto otherPath = QString("tracks/\"Bass\"/effects/\"Peak Controller\"");
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto panning = QString("tracks/\"Bass\"/knobs/\"Panning\"");
		const auto reason = [](const ControlError& error) { return error.data["reason"].toString(); };

		auto error = fail("set_controller_targets", {{"controller", amp["path"]}, {"add", QJsonArray{volume}}});
		QCOMPARE(error.code, int(ControlError::InvalidParams));
		QCOMPARE(reason(error), QString("not_a_controller"));
		error = fail("set_controller_targets", {{"controller", "tracks/\"Bass\""}, {"add", QJsonArray{volume}}});
		QCOMPARE(reason(error), QString("wrong_object"));
		QCOMPARE(reason(fail("set_controller_targets", {{"controller", peakPath}})), QString("no_params"));
		QCOMPARE(reason(fail("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{}}})),
			QString("no_params"));
		QCOMPARE(reason(fail("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{}},
			{"remove", QJsonArray{}}})), QString("no_params"));
		error = fail("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{volume}}, {"replace", 1}});
		QCOMPARE(reason(error), QString("bad_value"));

		error = fail("set_controller_targets", {{"controller", peakPath}, {"remove", QJsonArray{volume}}});
		QCOMPARE(reason(error), QString("target_not_found"));
		QCOMPARE(error.data["index"].toInt(), 0);
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{volume}}});
		error = fail("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{volume}},
			{"remove", QJsonArray{volume}}});
		QCOMPARE(reason(error), QString("conflicting_params"));
		QCOMPARE(error.data["param"].toString(), QString("add"));

		// Switches, choice lists and "Mixer channel"
		for (const auto& knob : {QString("tracks/\"Bass\"/knobs/\"Mute\""), QString("mixer/\"Drums\"/knobs/\"Mute\""),
			QString("tracks/\"Bass\"/knobs/\"Mixer channel\""), amp["path"].toString() + "/knobs/\"Effect enabled\""})
		{
			error = fail("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{panning, knob}}});
			QVERIFY2(reason(error) == "unsupported_knob", qPrintable(knob));
			QCOMPARE(error.data["index"].toInt(), 1);
		}

		// Loops: a knob of the effect itself, and a loop through another Peak Controller
		error = fail("set_controller_targets", {{"controller", peakPath},
			{"add", QJsonArray{peakPath + "/knobs/\"Attack\""}}});
		QCOMPARE(reason(error), QString("controller_loop"));
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{otherPath + "/knobs/\"Base value\""}}});
		error = fail("set_controller_targets", {{"controller", otherPath},
			{"add", QJsonArray{peakPath + "/knobs/\"Modulation amount\""}}});
		QCOMPARE(reason(error), QString("controller_loop"));
		// Not a loop: the other effect controls a knob that does not change the first one
		ok("set_controller_targets", {{"controller", otherPath}, {"add", QJsonArray{amp["path"].toString() + "/knobs/\"Volume\""}}});
		ok("set_controller_targets", {{"controller", otherPath},
			{"remove", QJsonArray{amp["path"].toString() + "/knobs/\"Volume\""}}});
		ok("set_controller_targets", {{"controller", peakPath}, {"remove", QJsonArray{otherPath + "/knobs/\"Base value\""}}});

		// A loop through a linked copy: the first effect controls a knob that is
		// linked to a knob of the other effect
		auto* ampVolume = effectKnob(dynamic_cast<Effect*>(Engine::projectJournal()->journallingObject(
			amp["handle"].toString().section(':', 2).toUInt())), "Volume");
		auto* otherBase = effectKnob(other.effect, "Base value");
		QVERIFY(ampVolume && otherBase);
		otherBase->linkToModel(ampVolume);
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{amp["path"].toString() + "/knobs/\"Volume\""}}});
		error = fail("set_controller_targets", {{"controller", otherPath},
			{"add", QJsonArray{peakPath + "/knobs/\"Modulation amount\""}}});
		QCOMPARE(reason(error), QString("controller_loop"));
		otherBase->unlink();
		ok("set_controller_targets", {{"controller", peakPath}, {"remove", QJsonArray{amp["path"].toString() + "/knobs/\"Volume\""}}});
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{otherPath + "/knobs/\"Base value\""}}});
		ok("set_controller_targets", {{"controller", otherPath}, {"add", QJsonArray{amp["path"].toString() + "/knobs/\"Volume\""}}});

		// Another Peak Controller
		error = fail("set_controller_targets", {{"controller", otherPath}, {"add", QJsonArray{panning, volume}}});
		QCOMPARE(reason(error), QString("already_controlled"));
		QCOMPARE(error.data["index"].toInt(), 1);
		QCOMPARE(error.data["controller"].toObject()["kind"].toString(), QString("peak"));
		QCOMPARE(error.data["controller"].toObject()["path"].toString(), peakPath);

		// Automation, also with replace
		addAutomationTrack("Auto");
		const auto clip = ok("add_automation_clip", {{"track", "tracks/\"Auto\""}, {"start", 0}});
		ok("set_automation_targets", {{"clip", clip["handle"]}, {"add", QJsonArray{panning}}});
		error = fail("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{panning}}, {"replace", true}});
		QCOMPARE(reason(error), QString("already_automated"));
		QCOMPARE(error.data["clips"].toArray()[0].toObject()["handle"].toString(), clip["handle"].toString());
		// set_automation_targets shows the controller of a knob
		const auto volumeClip = ok("add_automation_clip", {{"track", "tracks/\"Auto\""}, {"start", 768}});
		ok("set_automation_targets", {{"clip", volumeClip["handle"]}, {"add", QJsonArray{volume}}});
		const auto targets = ok("get_automation", {{"clip", volumeClip["handle"]}})["targets"].toArray();
		auto controlled = 0;
		for (const auto& target : targets)
		{
			if (target.toObject().contains("controller"))
			{
				++controlled;
				QCOMPARE(target.toObject()["controller"].toObject()["path"].toString(), peakPath);
			}
		}
		QCOMPARE(controlled, 1);

		// An error in one entry changes nothing
		QCOMPARE(peakTargets(peakPath).size(), 2);
		error = fail("set_controller_targets", {{"controller", peakPath},
			{"remove", QJsonArray{volume}}, {"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Pitch\"", "tracks/\"Bass\"/knobs/\"Mute\""}}});
		QCOMPARE(reason(error), QString("unsupported_knob"));
		QCOMPARE(peakTargets(peakPath).size(), 2);
		QVERIFY(peakTargets(peakPath).contains(volume));
	}

	//! An undo that brings back automation on a linked knob cuts the link, because a
	//! knob cannot have automation and a Peak Controller. A redo makes the link again.
	void undoThatBringsBackAutomationCutsLink()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto peak = addPeak("mixer/\"Drums\"");
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		addAutomationTrack("Auto");
		const auto clip = ok("add_automation_clip", {{"track", "tracks/\"Auto\""}, {"start", 0}});
		ok("set_automation_targets", {{"clip", clip["handle"]}, {"add", QJsonArray{volume}}});
		ok("remove_clip", {{"clip", clip["handle"]}});
		QVERIFY(!bass->volumeModel()->isAutomated());
		ok("set_controller_targets", {{"controller", peak.handle}, {"add", QJsonArray{volume}}});

		ok("undo");
		QVERIFY(bass->volumeModel()->isAutomated());
		QVERIFY(!bass->volumeModel()->controllerConnection());
		QVERIFY(peakTargets("mixer/\"Drums\"/effects/\"Peak Controller\"").isEmpty());

		ok("redo");
		QVERIFY(!bass->volumeModel()->isAutomated());
		QVERIFY(bass->volumeModel()->controllerConnection());
		QCOMPARE(bass->volumeModel()->controllerConnection()->getController(), peak.controller);
	}

	//! A knob with a MIDI or an LFO controller needs replace. The replace takes it over.
	void setControllerTargetsReplacesMidiAndLfo()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		addPeak("mixer/\"Drums\"");
		const auto peakPath = QString("mixer/\"Drums\"/effects/\"Peak Controller\"");
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto panning = QString("tracks/\"Bass\"/knobs/\"Panning\"");

		// A MIDI connection owns its controller
		auto* midi = Controller::create(Controller::ControllerType::Midi, Engine::getSong());
		bass->volumeModel()->setControllerConnection(new ControllerConnection(midi));
		auto* lfo = Controller::create(Controller::ControllerType::Lfo, Engine::getSong());
		Engine::getSong()->addController(lfo);
		bass->panningModel()->setControllerConnection(new ControllerConnection(lfo));

		// set_param on a controlled knob is an error, for each kind of controller
		for (const auto& knob : {volume, panning})
		{
			const auto error = fail("set_param", {{"knob", knob}, {"value", 10}});
			QCOMPARE(error.data["reason"].toString(), QString("controlled"));
		}

		auto error = fail("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{volume}}});
		QCOMPARE(error.data["reason"].toString(), QString("already_controlled"));
		QCOMPARE(error.data["controller"].toObject()["kind"].toString(), QString("midi"));
		QVERIFY(!error.data["controller"].toObject().contains("handle"));
		error = fail("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{panning}}});
		QCOMPARE(error.data["controller"].toObject()["kind"].toString(), QString("lfo"));
		QCOMPARE(error.data["controller"].toObject()["name"].toString(), lfo->name());

		const auto result = ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{volume, panning}},
			{"replace", true}});
		QCOMPARE(result["linked"].toInt(), 2);
		const auto replaced = result["replaced"].toArray();
		QCOMPARE(replaced.size(), 2);
		QCOMPARE(replaced[0].toObject()["path"].toString(), volume);
		QCOMPARE(replaced[0].toObject()["controller"].toObject()["kind"].toString(), QString("midi"));
		QCOMPARE(replaced[1].toObject()["controller"].toObject()["kind"].toString(), QString("lfo"));
		QCOMPARE(peakTargets(peakPath), (QStringList{panning, volume}));
		// The LFO controller stays in the song, with no link
		QVERIFY(std::find(Engine::getSong()->controllers().begin(), Engine::getSong()->controllers().end(), lfo)
			!= Engine::getSong()->controllers().end());
		QCOMPARE(lfo->connectionCount(), 0);

		// set_param names the knobs of the Peak Controller
		error = fail("set_param", {{"knob", volume}, {"value", 10}});
		QCOMPARE(error.data["reason"].toString(), QString("controlled"));
		QCOMPARE(error.data["controller"].toObject()["path"].toString(), peakPath);
		QVERIFY(error.message.contains("Base value"));
		QVERIFY(error.message.contains("Modulation amount"));
	}

	//! Acts as if a MIDI device sent a control change. The channel starts at 1.
	void sendCc(const QString& device, int channel, int cc, int value)
	{
		m_midi->receive(device, MidiEvent(MidiControlChange, static_cast<int8_t>(channel - 1),
			static_cast<int16_t>(cc), static_cast<int16_t>(value)));
	}

	static QString reason(const ControlError& error) { return error.data["reason"].toString(); }

	//! The "controller" object that list_params gives for a knob, or an empty object
	QJsonObject knobController(const QString& knob)
	{
		const auto knobs = ok("list_params", {{"target", knob}})["knobs"].toArray();
		return knobs[0].toObject()["controller"].toObject();
	}

	void setMidiControllerLinksAKnob()
	{
		useFakeMidi();
		const auto track = addMidiTrack("Bass");
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto volume = track + "/knobs/\"Volume\"";
		const auto apc = QString("APC Key 25:APC Key 25");
		ok("set_param", {{"knob", volume}, {"value", 50}});

		const auto result = ok("set_midi_controller", {{"knob", volume}, {"cc", 48}, {"channel", 1},
			{"device", apc}});
		QCOMPARE(result["knob"].toObject()["path"].toString(), QString("tracks/\"Bass\"/knobs/\"Volume\""));
		const auto controller = result["controller"].toObject();
		QCOMPARE(controller["kind"].toString(), QString("midi"));
		QCOMPARE(controller["name"].toString(), QString("MIDI ch1 ctrl48"));
		QCOMPARE(controller["cc"].toInt(), 48);
		QCOMPARE(controller["channel"].toInt(), 1);
		QCOMPARE(strings(controller["inputs"]), QStringList{apc});
		QVERIFY(result["replaced"].isNull());
		QCOMPARE(knobController(volume), controller);

		// The knob keeps its value until the hardware knob moves
		QCOMPARE(settledValue(bass->volumeModel()), 50.f);
		sendCc(apc, 1, 48, 127);
		QCOMPARE(settledValue(bass->volumeModel()), bass->volumeModel()->maxValue());
		// Another CC, another channel and another device do nothing
		sendCc(apc, 1, 49, 0);
		sendCc(apc, 2, 48, 0);
		sendCc("IAC Driver:Bus 1", 1, 48, 0);
		QCOMPARE(settledValue(bass->volumeModel()), bass->volumeModel()->maxValue());
		sendCc(apc, 1, 48, 0);
		QCOMPARE(settledValue(bass->volumeModel()), bass->volumeModel()->minValue());

		QCOMPARE(reason(fail("set_param", {{"knob", volume}, {"value", 10}})), QString("controlled"));

		// The link is in the saved file, so LMMS makes it again on load
		const auto file = QDir(QDir::tempPath()).filePath("lmms-set-midi-controller-test.mmp");
		ok("save_project", {{"path", file}, {"overwrite", true}});
		QFile in(file);
		QVERIFY(in.open(QIODevice::ReadOnly));
		const auto text = QString::fromUtf8(in.readAll());
		in.close();
		QFile::remove(file);
		QVERIFY(text.contains("inputcontroller=\"48\""));
		QVERIFY(text.contains("inports=\"APC Key 25:APC Key 25\""));
	}

	void setMidiControllerWithNoDeviceListensToAllInputs()
	{
		useFakeMidi();
		const auto track = addMidiTrack("Bass");
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto panning = track + "/knobs/\"Panning\"";

		const auto controller = ok("set_midi_controller", {{"knob", panning}, {"cc", 20}})["controller"].toObject();
		// Channel 0 is all channels
		QCOMPARE(controller["channel"].toInt(), 0);
		QCOMPARE(strings(controller["inputs"]).size(), 3);
		sendCc("Synth, Port 1", 9, 20, 127);
		QCOMPARE(settledValue(bass->panningModel()), bass->panningModel()->maxValue());
	}

	void setMidiControllerReplacesAndRemoves()
	{
		useFakeMidi();
		const auto track = addMidiTrack("Bass");
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto volume = track + "/knobs/\"Volume\"";
		const auto apc = QString("APC Key 25:APC Key 25");
		ok("set_midi_controller", {{"knob", volume}, {"cc", 48}, {"channel", 1}, {"device", apc}});

		// A knob with a controller needs replace, also for a new MIDI link
		auto error = fail("set_midi_controller", {{"knob", volume}, {"cc", 49}, {"channel", 1}, {"device", apc}});
		QCOMPARE(error.data["reason"].toString(), QString("already_controlled"));
		QCOMPARE(error.data["controller"].toObject()["cc"].toInt(), 48);
		QCOMPARE(knobController(volume)["cc"].toInt(), 48);

		const auto result = ok("set_midi_controller", {{"knob", volume}, {"cc", 49}, {"channel", 1},
			{"device", apc}, {"replace", true}});
		QCOMPARE(result["replaced"].toObject()["cc"].toInt(), 48);
		QCOMPARE(result["controller"].toObject()["cc"].toInt(), 49);
		sendCc(apc, 1, 48, 127);
		QVERIFY(settledValue(bass->volumeModel()) < bass->volumeModel()->maxValue());
		sendCc(apc, 1, 49, 127);
		QCOMPARE(settledValue(bass->volumeModel()), bass->volumeModel()->maxValue());

		// A null cc removes the link
		const auto removed = ok("set_midi_controller", {{"knob", volume}, {"cc", QJsonValue::Null}});
		QVERIFY(removed["controller"].isNull());
		QCOMPARE(removed["replaced"].toObject()["cc"].toInt(), 49);
		QVERIFY(knobController(volume).isEmpty());
		ok("set_param", {{"knob", volume}, {"value", 30}});
		QCOMPARE(reason(fail("set_midi_controller", {{"knob", volume}, {"cc", QJsonValue::Null}})),
			QString("not_midi_controlled"));
	}

	void setMidiControllerErrors()
	{
		useFakeMidi();
		const auto track = addMidiTrack("Bass");
		const auto volume = track + "/knobs/\"Volume\"";
		const auto check = [&](const QJsonObject& params, const QString& expected) {
			QCOMPARE(reason(fail("set_midi_controller", params)), expected);
			QVERIFY(knobController(volume).isEmpty());
		};
		check({{"knob", volume}, {"cc", 128}}, "out_of_range");
		check({{"knob", volume}, {"cc", -1}}, "out_of_range");
		check({{"knob", volume}, {"cc", 1.5}}, "not_whole");
		check({{"knob", volume}, {"cc", "48"}}, "bad_value");
		check({{"knob", volume}, {"cc", 48}, {"channel", 17}}, "out_of_range");
		check({{"knob", volume}, {"cc", 48}, {"device", "No such device"}}, "unknown_midi_device");
		check({{"knob", volume}, {"cc", 48}, {"replace", 1}}, "bad_value");
		check({{"knob", volume}, {"cc", QJsonValue::Null}, {"channel", 1}}, "conflicting_params");
		check({{"knob", track + "/knobs/\"Mixer channel\""}, {"cc", 48}}, "unsupported_knob");
		QVERIFY(fail("set_midi_controller", {{"knob", volume}}).message.contains("'cc'"));
	}

	// ---------------------------------------------------------------------
	// Per-link ranges
	// ---------------------------------------------------------------------

	//! A MIDI link with a range moves the knob from min (CC 0) to max (CC 127)
	void midiLinkRangeMovesKnobBetweenMinAndMax()
	{
		useFakeMidi();
		const auto track = addMidiTrack("Bass");
		auto* volume = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front())->volumeModel();
		const auto path = track + "/knobs/\"Volume\"";
		const auto apc = QString("APC Key 25:APC Key 25");

		const auto result = ok("set_midi_controller", {{"knob", path}, {"cc", 48}, {"min", 20}, {"max", 140}});
		QCOMPARE(result["knob"].toObject()["min"].toDouble(), 20.);
		QCOMPARE(result["knob"].toObject()["max"].toDouble(), 140.);
		sendCc(apc, 1, 48, 0);
		QCOMPARE(settledValue(volume), 20.f);
		sendCc(apc, 1, 48, 127);
		QCOMPARE(settledValue(volume), 140.f);
	}

	//! A constant rack LFO "Wobble" at a value from 0 to 1
	void constantWobble(float value)
	{
		ok("add_controller", {{"name", "Wobble"}});
		ok("set_param", {{"knob", "controllers/\"Wobble\"/knobs/\"Oscillator amount\""}, {"value", 0}});
		ok("set_param", {{"knob", "controllers/\"Wobble\"/knobs/\"Base value\""}, {"value", value}});
	}

	//! The value of a knob after some periods. Unlike settledValue, this also moves
	//! the period counter of the knobs, so that a knob of the LFO ends its ramp.
	static float steadyValue(AutomatableModel* knob)
	{
		auto value = 0.f;
		for (auto p = 0; p < 4; ++p)
		{
			Controller::triggerFrameCounter();
			AutomatableModel::incrementPeriodCounter();
			value = knob->value<float>();
		}
		return value;
	}

	//! The values of the sample-exact buffer of a knob in the next period
	static std::vector<float> bufferValues(AutomatableModel* knob)
	{
		Controller::triggerFrameCounter();
		AutomatableModel::incrementPeriodCounter();
		auto* buffer = knob->valueBuffer();
		if (!buffer) { return {}; }
		return std::vector<float>(buffer->values(), buffer->values() + buffer->length());
	}

	//! A range with min above max turns the link upside down. The range applies
	//! to the value and to the sample-exact buffer.
	void lfoLinkRangeAppliesToValueAndBuffer()
	{
		auto* bass = addInstrumentTrack("Bass");
		constantWobble(0.25f);
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");

		const auto result = ok("set_controller_targets", {{"controller", "controllers/\"Wobble\""},
			{"add", QJsonArray{QJsonObject{{"knob", volume}, {"min", 150}, {"max", 50}}}}});
		QCOMPARE(result["linked"].toInt(), 1);
		const auto target = result["targets"].toArray()[0].toObject();
		QCOMPARE(target["min"].toDouble(), 150.);
		QCOMPARE(target["max"].toDouble(), 50.);
		// 150 + (50 - 150) * 0.25
		QCOMPARE(steadyValue(bass->volumeModel()), 125.f);
		const auto values = bufferValues(bass->volumeModel());
		QVERIFY(!values.empty());
		for (const auto value : values) { QCOMPARE(value, 125.f); }
	}

	//! On a log-scale knob the link moves in a straight line between the log
	//! positions of min and max
	void linkRangeFollowsLogScale()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		auto* bass = addInstrumentTrack("Bass");
		const auto eq = addEffect("tracks/\"Bass\"", "eq");
		auto* effect = bass->audioBusHandle()->effects()->effects().front();
		auto* cutoff = effectKnob(effect, "LP freq");
		QVERIFY(cutoff && cutoff->isScaleLogarithmic());
		const auto path = eq["path"].toString() + "/knobs/\"LP freq\"";

		// At the middle of the controller, the knob is at the log middle of 200 and 2000
		constantWobble(0.5f);
		ok("set_controller_targets", {{"controller", "controllers/\"Wobble\""},
			{"add", QJsonArray{QJsonObject{{"knob", path}, {"min", 200}, {"max", 2000}}}}});
		const auto middle = steadyValue(cutoff);
		// On the knob's own scale, the value is half way between the positions of 200 and 2000
		const auto halfWay = (cutoff->normValue(200) + cutoff->normValue(2000)) / 2;
		QVERIFY2(qAbs(cutoff->normValue(middle) - halfWay) < 1e-4f, qPrintable(QString::number(middle)));
		// Below the linear middle (1100), as a log curve is
		QVERIFY(middle > 200 && middle < 1100);
		for (const auto value : bufferValues(cutoff)) { QCOMPARE(value, middle); }

		// The ends are exact
		ok("set_param", {{"knob", "controllers/\"Wobble\"/knobs/\"Base value\""}, {"value", 0}});
		QVERIFY(qAbs(steadyValue(cutoff) - 200.f) < 0.01f);
		ok("set_param", {{"knob", "controllers/\"Wobble\"/knobs/\"Base value\""}, {"value", 1}});
		QVERIFY(qAbs(steadyValue(cutoff) - 2000.f) < 0.1f);
	}

	//! The "link_range" that list_params gives for a knob
	QJsonObject linkRange(const QString& knob) { return listedKnob(knob)["link_range"].toObject(); }

	//! An entry with a range on a knob that is linked already changes only the
	//! range. A missing end stays, and null puts an end back to the limit.
	void linkRangeChangesOnExistingLink()
	{
		auto* bass = addInstrumentTrack("Bass");
		constantWobble(0.5f);
		auto* lfo = Engine::getSong()->controllers()[0];
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto wobble = QString("controllers/\"Wobble\"");
		const auto add = [&](const QJsonValue& entry) {
			return ok("set_controller_targets", {{"controller", wobble}, {"add", QJsonArray{entry}}});
		};
		Engine::projectJournal()->clearJournal();

		auto result = add(volume);
		QCOMPARE(result["ranged"].toInt(), 0);
		// The full range shows too
		QCOMPARE(linkRange(volume), (QJsonObject{{"min", 0}, {"max", 200}}));
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);

		result = add(QJsonObject{{"knob", volume}, {"min", 40}});
		QCOMPARE(result["linked"].toInt(), 0);
		QCOMPARE(result["ranged"].toInt(), 1);
		QCOMPARE(result["targets"].toArray()[0].toObject()["min"].toDouble(), 40.);
		QCOMPARE(result["targets"].toArray()[0].toObject()["max"].toDouble(), 200.);
		QCOMPARE(lfo->connectionCount(), 1);
		QCOMPARE(steadyValue(bass->volumeModel()), 120.f);

		result = add(QJsonObject{{"knob", volume}, {"max", 100}});
		QCOMPARE(result["ranged"].toInt(), 1);
		QCOMPARE(linkRange(volume), (QJsonObject{{"min", 40}, {"max", 100}}));
		QCOMPARE(steadyValue(bass->volumeModel()), 70.f);

		// A plain knob that is linked keeps its range, and the same range is no change
		result = add(volume);
		QCOMPARE(result["linked"].toInt(), 0);
		QCOMPARE(result["ranged"].toInt(), 0);
		QCOMPARE(add(QJsonObject{{"knob", volume}, {"min", 40}, {"max", 100}})["ranged"].toInt(), 0);
		QCOMPARE(linkRange(volume), (QJsonObject{{"min", 40}, {"max", 100}}));

		result = add(QJsonObject{{"knob", volume}, {"min", QJsonValue::Null}});
		QCOMPARE(result["ranged"].toInt(), 1);
		QCOMPARE(linkRange(volume), (QJsonObject{{"min", 0}, {"max", 100}}));
		QCOMPARE(steadyValue(bass->volumeModel()), 50.f);
		// No undo step, the same as a link
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	//! A bad range is refused and changes nothing
	void linkRangeErrors()
	{
		useFakeMidi();
		addMidiTrack("Bass");
		constantWobble(0.5f);
		const auto volume = QString("tracks/0/knobs/\"Volume\"");
		const auto wobble = QString("controllers/\"Wobble\"");
		const auto addError = [&](const QJsonObject& entry) {
			return fail("set_controller_targets", {{"controller", wobble}, {"add", QJsonArray{entry}}});
		};

		auto error = addError({{"knob", volume}, {"min", 300}});
		QCOMPARE(reason(error), QString("out_of_range"));
		QCOMPARE(error.data["param"].toString(), QString("add"));
		QCOMPARE(error.data["index"].toInt(), 0);
		QCOMPARE(error.data["field"].toString(), QString("min"));
		QCOMPARE(error.data["min"].toDouble(), 0.);
		QCOMPARE(error.data["max"].toDouble(), 200.);
		QVERIFY(!listedKnob(volume)["controlled"].toBool());

		error = addError({{"knob", volume}, {"min", 100}, {"max", 100}});
		QCOMPARE(reason(error), QString("empty_range"));
		const auto step = listedKnob(volume)["step"].toDouble();
		QVERIFY(step > 0);
		error = addError({{"knob", volume}, {"max", 50 + step / 2}});
		QCOMPARE(reason(error), QString("off_step"));
		QCOMPARE(error.data["field"].toString(), QString("max"));
		QCOMPARE(error.data["step"].toDouble(), step);
		QCOMPARE(reason(addError({{"knob", volume}, {"low", 1}})), QString("unknown_field"));
		QCOMPARE(reason(addError({{"min", 1}})), QString("bad_value"));
		QVERIFY(!listedKnob(volume)["controlled"].toBool());

		// One end that makes the range of a link empty
		ok("set_controller_targets", {{"controller", wobble}, {"add", QJsonArray{QJsonObject{{"knob", volume}, {"min", 40}}}}});
		QCOMPARE(reason(addError({{"knob", volume}, {"max", 40}})), QString("empty_range"));
		QCOMPARE(linkRange(volume), (QJsonObject{{"min", 40}, {"max", 200}}));

		// The same reasons on set_midi_controller, with the param names "min" and "max"
		const auto midiError = [&](const QJsonObject& range) {
			auto params = range;
			params["knob"] = volume;
			params["cc"] = 48;
			params["replace"] = true;
			return fail("set_midi_controller", params);
		};
		error = midiError({{"max", -1}});
		QCOMPARE(reason(error), QString("out_of_range"));
		QCOMPARE(error.data["param"].toString(), QString("max"));
		QCOMPARE(reason(midiError({{"min", 0}, {"max", 0}})), QString("empty_range"));
		QCOMPARE(reason(midiError({{"min", step / 2}})), QString("off_step"));
		QCOMPARE(reason(fail("set_midi_controller", {{"knob", volume}, {"cc", QJsonValue::Null}, {"min", 3}})),
			QString("conflicting_params"));
		QCOMPARE(knobController(volume)["kind"].toString(), QString("lfo"));
	}

	//! A choice list takes option names or indexes. A second call with the same CC
	//! changes only the range. A replace shows the old range and starts the new
	//! link with the range of its entry, or the full range.
	void midiLinkRangeOnChoiceListAndReplace()
	{
		useFakeMidi();
		const auto track = addMidiTrack("Bass");
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		if (!hasTripleOscillator(bass)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto direction = track + "/knobs/\"Arpeggio\"/\"Arpeggio direction\"";

		auto result = ok("set_midi_controller", {{"knob", direction}, {"cc", 50}, {"min", "Down"}, {"max", "up"}});
		QCOMPARE(result["knob"].toObject()["min"].toInt(), 1);
		QCOMPARE(result["knob"].toObject()["max"].toInt(), 0);
		QCOMPARE(linkRange(direction), (QJsonObject{{"min", 1}, {"max", 0}, {"min_option", "Down"},
			{"max_option", "Up"}}));
		sendCc(apc, 1, 50, 0);
		QCOMPARE(settledValue(listedKnobModel(bass, "Arpeggio direction")), 1.f);
		sendCc(apc, 1, 50, 127);
		QCOMPARE(settledValue(listedKnobModel(bass, "Arpeggio direction")), 0.f);

		// The link stays: the same connection, with a new range
		auto* connection = listedKnobModel(bass, "Arpeggio direction")->controllerConnection();
		result = ok("set_midi_controller", {{"knob", direction}, {"cc", 50}, {"max", 2}});
		QVERIFY(result["replaced"].isNull());
		QCOMPARE(result["controller"].toObject()["cc"].toInt(), 50);
		QCOMPARE(listedKnobModel(bass, "Arpeggio direction")->controllerConnection(), connection);
		QCOMPARE(linkRange(direction)["max_option"].toString(), QString("Up and down"));
		QCOMPARE(linkRange(direction)["min"].toInt(), 1);

		// Replace: the old range shows, and the new link has the range of its entry or the full range
		const auto volume = track + "/knobs/\"Volume\"";
		ok("set_midi_controller", {{"knob", volume}, {"cc", 48}, {"min", 20}, {"max", 140}});
		constantWobble(0.5f);
		result = ok("set_controller_targets", {{"controller", "controllers/\"Wobble\""}, {"add", QJsonArray{volume}},
			{"replace", true}});
		const auto replaced = result["replaced"].toArray()[0].toObject();
		QCOMPARE(replaced["controller"].toObject()["kind"].toString(), QString("midi"));
		QCOMPARE(replaced["min"].toDouble(), 20.);
		QCOMPARE(replaced["max"].toDouble(), 140.);
		QCOMPARE(linkRange(volume), (QJsonObject{{"min", 0}, {"max", 200}}));
		result = ok("set_midi_controller", {{"knob", volume}, {"cc", 48}, {"min", 60}, {"replace", true}});
		QCOMPARE(result["replaced"].toObject()["kind"].toString(), QString("lfo"));
		QCOMPARE(result["replaced"].toObject()["min"].toDouble(), 0.);
		QCOMPARE(linkRange(volume), (QJsonObject{{"min", 60}, {"max", 200}}));
	}

	//! The link elements of a knob in a saved song, by the element name of the knob
	static QList<QDomElement> savedLinks(const QString& file, const QString& name)
	{
		auto doc = QDomDocument{};
		QFile in(file);
		[&] { QVERIFY(in.open(QIODevice::ReadOnly)); }();
		[&] { QVERIFY(bool(doc.setContent(&in))); }();
		auto out = QList<QDomElement>{};
		const auto connections = doc.elementsByTagName("connection");
		for (auto i = 0; i < connections.size(); ++i)
		{
			const auto link = connections.at(i).toElement().firstChildElement(name);
			if (!link.isNull()) { out << link; }
		}
		return out;
	}

	//! Ranges save as attributes on the link element, only when they are not
	//! the full range, and load again. A MIDI link keeps its controller child.
	void linkRangeStaysAfterSaveAndLoad()
	{
		useFakeMidi();
		newProjectWithNoFile();
		addMidiTrack("Bass");
		addMidiTrack("Lead");
		constantWobble(0.25f);
		const auto bassVolume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto bassPanning = QString("tracks/\"Bass\"/knobs/\"Panning\"");
		const auto leadVolume = QString("tracks/\"Lead\"/knobs/\"Volume\"");
		ok("set_controller_targets", {{"controller", "controllers/\"Wobble\""}, {"add", QJsonArray{
			QJsonObject{{"knob", bassVolume}, {"min", 150}, {"max", 50}}, bassPanning}}});
		ok("set_midi_controller", {{"knob", leadVolume}, {"cc", 48}, {"min", 20}, {"max", 140}});
		QTemporaryDir dir;
		const auto file = dir.filePath("ranges.mmp");
		ok("save_project", {{"path", file}});

		const auto volumes = savedLinks(file, "vol");
		QCOMPARE(volumes.size(), 2);
		for (const auto& link : volumes)
		{
			QVERIFY(link.hasAttribute("range_min") && link.hasAttribute("range_max"));
		}
		const auto midi = volumes[0].hasAttribute("id") ? volumes[1] : volumes[0];
		QCOMPARE(midi.attribute("range_min").toFloat(), 20.f);
		QCOMPARE(midi.attribute("range_max").toFloat(), 140.f);
		QVERIFY(!midi.firstChildElement().isNull());
		// A link over the full range saves as before
		const auto pannings = savedLinks(file, "pan");
		QCOMPARE(pannings.size(), 1);
		QVERIFY(!pannings[0].hasAttribute("range_min") && !pannings[0].hasAttribute("range_max"));

		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(file);
		QCOMPARE(linkRange(bassVolume), (QJsonObject{{"min", 150}, {"max", 50}}));
		QCOMPARE(linkRange(bassPanning), (QJsonObject{{"min", -100}, {"max", 100}}));
		QCOMPARE(linkRange(leadVolume), (QJsonObject{{"min", 20}, {"max", 140}}));
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		QCOMPARE(steadyValue(bass->volumeModel()), 125.f);
	}

	//! A range in a file never makes a load fail. A missing end is the limit, a
	//! value outside the limits is clamped, and equal ends are accepted.
	void linkRangeLoadIsLenient()
	{
		newProjectWithNoFile();
		addInstrumentTrack("Bass");
		addInstrumentTrack("Lead");
		addInstrumentTrack("Pad");
		constantWobble(0.5f);
		ok("set_controller_targets", {{"controller", "controllers/\"Wobble\""}, {"add", QJsonArray{
			"tracks/\"Bass\"/knobs/\"Volume\"", "tracks/\"Lead\"/knobs/\"Volume\"", "tracks/\"Pad\"/knobs/\"Volume\""}}});
		QTemporaryDir dir;
		const auto file = dir.filePath("hand.mmp");
		ok("save_project", {{"path", file}});

		// Edit the file as a person or another program can
		auto doc = QDomDocument{};
		{
			QFile in(file);
			QVERIFY(in.open(QIODevice::ReadOnly));
			QVERIFY(bool(doc.setContent(&in)));
		}
		const auto tracks = doc.elementsByTagName("track");
		for (auto i = 0; i < tracks.size(); ++i)
		{
			const auto track = tracks.at(i).toElement();
			auto link = track.elementsByTagName("connection").at(0).toElement().firstChildElement("vol");
			if (track.attribute("name") == "Bass") { link.setAttribute("range_max", "50"); }
			if (track.attribute("name") == "Lead") { link.setAttribute("range_min", "-30"); link.setAttribute("range_max", "900"); }
			if (track.attribute("name") == "Pad") { link.setAttribute("range_min", "80"); link.setAttribute("range_max", "80"); }
		}
		{
			QFile out(file);
			QVERIFY(out.open(QIODevice::WriteOnly));
			out.write(doc.toByteArray());
		}

		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(file);
		QCOMPARE(linkRange("tracks/\"Bass\"/knobs/\"Volume\""), (QJsonObject{{"min", 0}, {"max", 50}}));
		QCOMPARE(linkRange("tracks/\"Lead\"/knobs/\"Volume\""), (QJsonObject{{"min", 0}, {"max", 200}}));
		QCOMPARE(linkRange("tracks/\"Pad\"/knobs/\"Volume\""), (QJsonObject{{"min", 80}, {"max", 80}}));
		auto* pad = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[2]);
		QCOMPARE(steadyValue(pad->volumeModel()), 80.f);
	}

	//! A range change makes no undo step. An undo or a redo over the socket, of an
	//! unrelated edit or of an older edit that loads the knob again, keeps it.
	void linkRangeStaysAfterSocketUndo()
	{
		useFakeMidi();
		addMidiTrack("Bass");
		addMidiTrack("Lead");
		constantWobble(0.25f);
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto volume = QString("tracks/0/knobs/\"Volume\"");
		const auto panning = QString("tracks/0/knobs/\"Panning\"");
		ok("set_controller_targets", {{"controller", "controllers/\"Wobble\""}, {"add", QJsonArray{volume}}});
		ok("set_midi_controller", {{"knob", panning}, {"cc", 48}});
		Engine::projectJournal()->clearJournal();

		// The step saves the track with links over the full range
		ok("rename_track", {{"track", "tracks/0"}, {"name", "Bass 2"}});
		ok("set_controller_targets", {{"controller", "controllers/\"Wobble\""},
			{"add", QJsonArray{QJsonObject{{"knob", volume}, {"min", 150}, {"max", 50}}}}});
		ok("set_midi_controller", {{"knob", panning}, {"cc", 48}, {"min", 50}, {"max", -50}});
		const auto expectedVolume = QJsonObject{{"min", 150}, {"max", 50}};
		const auto expectedPanning = QJsonObject{{"min", 50}, {"max", -50}};

		// An unrelated edit and its undo
		ok("set_param", {{"knob", "tracks/1/knobs/\"Volume\""}, {"value", 70}});
		ok("undo");
		QCOMPARE(linkRange(volume), expectedVolume);
		QCOMPARE(linkRange(panning), expectedPanning);

		// The undo of the rename loads the track again from the state before the ranges
		ok("undo");
		QCOMPARE(bass->name(), QString("Bass"));
		QCOMPARE(linkRange(volume), expectedVolume);
		QCOMPARE(linkRange(panning), expectedPanning);
		QCOMPARE(steadyValue(bass->volumeModel()), 125.f);
		ok("redo");
		QCOMPARE(bass->name(), QString("Bass 2"));
		QCOMPARE(linkRange(volume), expectedVolume);
		QCOMPARE(linkRange(panning), expectedPanning);
	}

	//! On a switch, min 1 and max 0 turn a MIDI link upside down
	void midiLinkRangeInvertsSwitch()
	{
		useFakeMidi();
		const auto track = addMidiTrack("Bass");
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto mute = track + "/knobs/\"Mute\"";
		const auto apc = QString("APC Key 25:APC Key 25");
		ok("set_midi_controller", {{"knob", mute}, {"cc", 51}, {"min", true}, {"max", 0}});
		QCOMPARE(linkRange(mute), (QJsonObject{{"min", 1}, {"max", 0}}));
		sendCc(apc, 1, 51, 0);
		QCOMPARE(settledValue(bass->getMutedModel()), 1.f);
		sendCc(apc, 1, 51, 127);
		QCOMPARE(settledValue(bass->getMutedModel()), 0.f);
	}

	//! A knob of the instrument track by its display name
	static AutomatableModel* listedKnobModel(InstrumentTrack* track, const QString& name)
	{
		for (auto* knob : track->findChildren<AutomatableModel*>())
		{
			if (knob->displayName() == name) { return knob; }
		}
		return nullptr;
	}

	//! The path of the Peak Controller that controls a knob, or an empty text
	QString controllerPath(const QString& knob)
	{
		const auto knobs = ok("list_params", {{"target", knob}})["knobs"].toArray();
		return knobs[0].toObject()["controller"].toObject()["path"].toString();
	}

	//! Links stay after the undo and the redo of an edit on another effect in the
	//! chain of the Peak Controller. The undo makes the whole chain again.
	void peakLinksStayAfterUndoOfAnotherEffect()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		addPeak("mixer/\"Drums\"");
		const auto peakPath = QString("mixer/\"Drums\"/effects/\"Peak Controller\"");
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{volume}}});
		Engine::projectJournal()->clearJournal();

		addEffect("mixer/\"Drums\"", "amplifier");
		ok("undo");
		QCOMPARE(effectNames("mixer/\"Drums\""), QStringList{"Peak Controller"});
		QCOMPARE(controllerPath(volume), peakPath);
		QCOMPARE(peakTargets(peakPath), QStringList{volume});
		QCOMPARE(settledValue(bass->volumeModel()), 100.f);
		ok("redo");
		QCOMPARE(effectNames("mixer/\"Drums\"").size(), 2);
		QCOMPARE(controllerPath(volume), peakPath);
		QCOMPARE(Engine::getSong()->controllers().size(), std::size_t{1});
	}

	//! remove_effect gives the links that it cut. An undo brings them back, a redo cuts them again.
	void peakLinksComeBackAfterUndoOfRemoval()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		addPeak("mixer/\"Drums\"");
		const auto peakPath = QString("mixer/\"Drums\"/effects/\"Peak Controller\"");
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto panning = QString("tracks/\"Bass\"/knobs/\"Panning\"");
		ok("set_param", {{"knob", volume}, {"value", 70}});
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{volume, panning}}});
		Engine::projectJournal()->clearJournal();

		const auto removed = ok("remove_effect", {{"effect", peakPath}});
		auto paths = QStringList{};
		for (const auto& target : removed["targets"].toArray()) { paths << target.toObject()["path"].toString(); }
		QCOMPARE(paths, (QStringList{panning, volume}));
		QCOMPARE(controllerPath(volume), QString{});
		QCOMPARE(bass->volumeModel()->value(), 70.f);

		ok("undo");
		QCOMPARE(controllerPath(volume), peakPath);
		QCOMPARE(controllerPath(panning), peakPath);
		ok("redo");
		QCOMPARE(controllerPath(volume), QString{});
		QCOMPARE(bass->volumeModel()->value(), 70.f);
		ok("undo");
		QCOMPARE(peakTargets(peakPath), (QStringList{panning, volume}));
	}

	//! The undo of an edit of the target knob from before the link keeps the link
	void peakLinkStaysAfterUndoOfOlderKnobEdit()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		addPeak("mixer/\"Drums\"");
		const auto peakPath = QString("mixer/\"Drums\"/effects/\"Peak Controller\"");
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto attack = QString("tracks/\"Bass\"/knobs/\"TripleOscillator\"/\"Osc 1 volume\"");
		Engine::projectJournal()->clearJournal();
		ok("set_param", {{"knob", volume}, {"value", 70}});
		ok("rename_track", {{"track", "tracks/\"Bass\""}, {"name", "Bass 2"}});
		const auto renamed = QString("tracks/\"Bass 2\"/knobs/\"Volume\"");
		const auto osc = QString("tracks/\"Bass 2\"/knobs/\"TripleOscillator\"/\"Osc 1 volume\"");
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{renamed, osc}}});

		// The undo of the rename loads the whole track again, also its instrument
		ok("undo");
		QCOMPARE(controllerPath(volume), peakPath);
		if (hasTripleOscillator(bass)) { QCOMPARE(controllerPath(attack), peakPath); }
		ok("undo");
		QCOMPARE(controllerPath(volume), peakPath);
		// The knob has its old value again, and gets it after an unlink
		ok("set_controller_targets", {{"controller", peakPath}, {"remove", QJsonArray{volume}}});
		QCOMPARE(bass->volumeModel()->value(), 100.f);
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{volume}}});
		ok("redo");
		ok("redo");
		QCOMPARE(controllerPath(renamed), peakPath);
		QCOMPARE(peakTargets(peakPath).size(), hasTripleOscillator(bass) ? 2 : 1);
	}

	//! LMMS saves a link as a place in the list of controllers. An undo that makes
	//! a Peak Controller again puts it at the end of the list. An older step of
	//! another track must not link its knobs to the wrong controller.
	void peakLinksStayWithTwoControllers()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		Engine::mixer()->createChannel();
		Engine::mixer()->mixerChannel(2)->m_name = "Hall";
		addPeak("mixer/\"Drums\"");
		addPeak("mixer/\"Hall\"");
		const auto drumsPeak = QString("mixer/\"Drums\"/effects/\"Peak Controller\"");
		const auto hallPeak = QString("mixer/\"Hall\"/effects/\"Peak Controller\"");
		ok("set_controller_targets", {{"controller", hallPeak}, {"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Volume\""}}});
		ok("set_controller_targets", {{"controller", drumsPeak}, {"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Panning\""}}});
		Engine::projectJournal()->clearJournal();

		// A step of the track with the links, then a step that makes the first Peak Controller again
		ok("rename_track", {{"track", "tracks/\"Bass\""}, {"name", "Sub"}});
		addEffect("mixer/\"Drums\"", "amplifier");
		ok("undo");
		ok("undo");
		QCOMPARE(controllerPath("tracks/\"Bass\"/knobs/\"Volume\""), hallPeak);
		QCOMPARE(controllerPath("tracks/\"Bass\"/knobs/\"Panning\""), drumsPeak);
		ok("redo");
		ok("redo");
		QCOMPARE(controllerPath("tracks/\"Sub\"/knobs/\"Volume\""), hallPeak);
		QCOMPARE(controllerPath("tracks/\"Sub\"/knobs/\"Panning\""), drumsPeak);
		// No knob holds a link to the dummy controller
		for (const auto& knob : allKnobs("tracks/\"Sub\""))
		{
			const auto entry = knob.toObject();
			QVERIFY2(!entry["controlled"].toBool() || entry["controller"].toObject()["kind"] == "peak",
				qPrintable(entry["path"].toString()));
		}
	}

	//! A Peak Controller and its target in the same chain. The undo makes both again.
	void peakLinkStaysInItsOwnChain()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		addPeak("tracks/\"Bass\"");
		const auto amp = addEffect("tracks/\"Bass\"", "amplifier");
		const auto peakPath = QString("tracks/\"Bass\"/effects/\"Peak Controller\"");
		const auto ampVolume = amp["path"].toString() + "/knobs/\"Volume\"";
		ok("set_controller_targets", {{"controller", peakPath}, {"add", QJsonArray{ampVolume}}});
		Engine::projectJournal()->clearJournal();

		addEffect("tracks/\"Bass\"", "amplifier");
		ok("undo");
		QCOMPARE(controllerPath(ampVolume), peakPath);
		ok("redo");
		QCOMPARE(controllerPath("tracks/\"Bass\"/effects/1/knobs/\"Volume\""), peakPath);
		QCOMPARE(controllerPath("tracks/\"Bass\"/effects/2/knobs/\"Volume\""), QString{});
	}

	//! The link and all values stay after a save and a load
	void peakLinkStaysAfterSaveAndLoad()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		newProjectWithNoFile();
		chainTargets();
		Engine::mixer()->createChannel();
		Engine::mixer()->mixerChannel(2)->m_name = "Hall";
		addPeak("mixer/\"Drums\"");
		addPeak("mixer/\"Hall\"");
		const auto drumsPeak = QString("mixer/\"Drums\"/effects/\"Peak Controller\"");
		const auto hallPeak = QString("mixer/\"Hall\"/effects/\"Peak Controller\"");
		ok("set_param", {{"knob", hallPeak + "/knobs/\"Base value\""}, {"value", 0.25}});
		ok("set_param", {{"knob", hallPeak + "/knobs/\"Modulation amount\""}, {"value", -0.5}});
		ok("set_param", {{"knob", "tracks/\"Bass\"/knobs/\"Volume\""}, {"value", 70}});
		ok("set_controller_targets", {{"controller", hallPeak}, {"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Volume\""}}});
		ok("set_controller_targets", {{"controller", drumsPeak}, {"add", QJsonArray{"mixer/\"Hall\"/knobs/\"Volume\""}}});
		QTemporaryDir dir;
		const auto file = dir.filePath("duck.mmp");
		ok("save_project", {{"path", file}});

		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(file);
		QCOMPARE(controllerPath("tracks/\"Bass\"/knobs/\"Volume\""), hallPeak);
		QCOMPARE(controllerPath("mixer/\"Hall\"/knobs/\"Volume\""), drumsPeak);
		const auto base = ok("list_params", {{"target", hallPeak + "/knobs/\"Base value\""}})["knobs"].toArray();
		QCOMPARE(base[0].toObject()["value"].toDouble(), 0.25);
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		// The own value of the knob, and the value from the controller
		ok("set_controller_targets", {{"controller", hallPeak}, {"remove", QJsonArray{"tracks/\"Bass\"/knobs/\"Volume\""}}});
		QCOMPARE(bass->volumeModel()->value(), 70.f);
		ok("set_controller_targets", {{"controller", hallPeak}, {"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Volume\""}}});
		QCOMPARE(settledValue(bass->volumeModel()), 50.f);
	}

	//! A cloned track with a Peak Controller gets its own effectId
	void clonedPeakGetsItsOwnId()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		const auto peak = addPeak("tracks/\"Bass\"");
		auto* clone = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front()->clone());
		auto* copy = clone->audioBusHandle()->effects()->effects().front();
		QCOMPARE(QString(copy->descriptor()->name), QString("peakcontrollereffect"));
		QVERIFY(static_cast<PeakControllerEffect*>(copy)->m_effectId
			!= static_cast<PeakControllerEffect*>(peak.effect)->m_effectId);
	}

	//! remove_send and remove_mixer_channel delete the knobs. The links go with
	//! them, and a later undo does not bring them back.
	void peakLinkGoesWithRemovedSendAndChannel()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		chainTargets();
		Engine::mixer()->createChannel();
		Engine::mixer()->mixerChannel(2)->m_name = "Hall";
		ok("add_send", {{"from", "mixer/\"Drums\""}, {"to", "mixer/\"Hall\""}, {"amount", 0.7}});
		addPeak("tracks/\"Bass\"");
		const auto peakPath = QString("tracks/\"Bass\"/effects/\"Peak Controller\"");
		ok("set_controller_targets", {{"controller", peakPath},
			{"add", QJsonArray{"mixer/\"Drums\"/sends/\"Hall\"", "mixer/\"Hall\"/knobs/\"Volume\""}}});
		QCOMPARE(peakTargets(peakPath).size(), 2);

		ok("remove_send", {{"from", "mixer/\"Drums\""}, {"to", "mixer/\"Hall\""}});
		QCOMPARE(peakTargets(peakPath), QStringList{"mixer/\"Hall\"/knobs/\"Volume\""});
		ok("remove_mixer_channel", {{"channel", "mixer/\"Hall\""}});
		QCOMPARE(peakTargets(peakPath), QStringList{});

		addEffect("tracks/\"Bass\"", "amplifier");
		ok("undo");
		ok("redo");
		QCOMPARE(peakTargets(peakPath), QStringList{});
	}

	// -----------------------------------------------------------------------
	// MIDI devices
	// -----------------------------------------------------------------------

	void listMidiDevicesGivesNamesAndAutomaticMark()
	{
		useFakeMidi();
		setAutomaticDevice("IAC Driver:Bus 1");
		const auto list = ok("list_midi_devices");
		QCOMPARE(list["driver"].toString(), QString("Fake MIDI"));
		QCOMPARE(list["has_device_list"].toBool(), true);
		const auto inputs = list["inputs"].toArray();
		QCOMPARE(inputs.size(), 3);
		QCOMPARE(inputs[0].toObject(), (QJsonObject{{"name", "APC Key 25:APC Key 25"}, {"automatic", false}}));
		QCOMPARE(inputs[1].toObject(), (QJsonObject{{"name", "IAC Driver:Bus 1"}, {"automatic", true}}));
		QCOMPARE(inputs[2].toObject(), (QJsonObject{{"name", "Synth, Port 1"}, {"automatic", false}}));
		QCOMPARE(list["outputs"].toArray(), (QJsonArray{QJsonObject{{"name", "APC Key 25:APC Key 25"}},
			QJsonObject{{"name", "IAC Driver:Bus 1"}}}));
		QVERIFY(list["driver_error"].isNull());
	}

	void listMidiDevicesGivesDriverError()
	{
		//! A driver that has no connection to the MIDI server of the system
		class BrokenMidiClient : public FakeMidiClient
		{
		public:
			BrokenMidiClient()
				: FakeMidiClient({}, {})
			{
				setDriverError("No MIDI server. Restart LMMS.");
			}
		};
		m_midi = new BrokenMidiClient;
		Engine::audioEngine()->setMidiClient(m_midi, "Fake MIDI");
		const auto list = ok("list_midi_devices");
		QCOMPARE(list["driver_error"].toString(), QString("No MIDI server. Restart LMMS."));
		QCOMPARE(list["inputs"].toArray(), QJsonArray{});
	}

	void listMidiDevicesOfRawDriver()
	{
		const auto list = ok("list_midi_devices");
		QCOMPARE(list["driver"].toString(), Engine::audioEngine()->midiClientName());
		QCOMPARE(list["has_device_list"].toBool(), false);
		QCOMPARE(list["inputs"].toArray(), QJsonArray{});
		QCOMPARE(list["outputs"].toArray(), QJsonArray{});
	}

	void listTracksGivesMidiOfInstrumentTracks()
	{
		useFakeMidi();
		addMidiTrack("Kick");
		auto* sample = Track::create(Track::Type::Sample, Engine::getSong());
		const auto tracks = ok("list_tracks")["tracks"].toArray();
		QCOMPARE(tracks[0].toObject()["midi"].toObject(), (QJsonObject{{"receive", false}, {"send", false},
			{"inputs", QJsonArray{}}, {"outputs", QJsonArray{}}, {"automatic_input", QJsonValue::Null}}));
		QVERIFY(!tracks[trackIndex(sample)].toObject().contains("midi"));
	}

	void listTracksGivesAutomaticInput()
	{
		useFakeMidi();
		setAutomaticDevice("APC Key 25:APC Key 25");
		const auto kick = addMidiTrack("Kick");
		dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0])->autoAssignMidiDevice(true);
		const auto midi = midiOf(kick);
		QCOMPARE(midi["receive"].toBool(), true);
		QCOMPARE(midi["inputs"].toArray(), QJsonArray{});
		QCOMPARE(midi["automatic_input"].toString(), QString("APC Key 25:APC Key 25"));
	}

	void listMidiDevicesGivesRepeatedNameOnce()
	{
		m_midi = new FakeMidiClient({"Bus", "Bus", "Keys"}, {"Bus", "Bus"});
		Engine::audioEngine()->setMidiClient(m_midi, "Fake MIDI");
		const auto list = ok("list_midi_devices");
		QCOMPARE(inputNames(list), (QStringList{"Bus", "Keys"}));
		QCOMPARE(list["outputs"].toArray(), (QJsonArray{QJsonObject{{"name", "Bus"}}}));
	}

	void listTracksGivesMidiOfRawDriver()
	{
		const auto kick = addMidiTrack("Kick");
		const auto midi = midiOf(kick);
		QCOMPARE(midi["inputs"].toArray(), QJsonArray{});
		QVERIFY(midi["automatic_input"].isNull());
	}

	void setMidiDevicesConnectsInput()
	{
		auto* midi = useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		const auto acid = addMidiTrack("Acid");
		auto* kickTrack = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0]);
		auto* acidTrack = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[1]);
		const auto entry = ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{"APC Key 25:APC Key 25"}}});
		QCOMPARE(entry["name"].toString(), QString("Kick"));
		QCOMPARE(entry["handle"], ok("list_tracks")["tracks"].toArray()[0].toObject()["handle"]);
		const auto result = entry["midi"].toObject();
		QCOMPARE(result["receive"].toBool(), true);
		QCOMPARE(strings(result["inputs"]), QStringList{"APC Key 25:APC Key 25"});
		QCOMPARE(strings(result["outputs"]), QStringList{});
		QCOMPARE(midiOf(kick), result);

		auto kickNotes = QSignalSpy(kickTrack, &InstrumentTrack::midiNoteOn);
		auto acidNotes = QSignalSpy(acidTrack, &InstrumentTrack::midiNoteOn);
		midi->receive("IAC Driver:Bus 1", MidiEvent(MidiNoteOn, 0, 60, 100));
		midi->receive("APC Key 25:APC Key 25", MidiEvent(MidiNoteOn, 0, 61, 100));
		QCOMPARE(kickNotes.count(), 1);
		QCOMPARE(acidNotes.count(), 0);
		midi->receive("APC Key 25:APC Key 25", MidiEvent(MidiNoteOff, 0, 61, 0));
		QCOMPARE(strings(midiOf(acid)["inputs"]), QStringList{});
	}

	void setMidiDevicesReplacesAddsAndRemoves()
	{
		auto* midi = useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		auto* port = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0])->midiPort();
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto iac = QString("IAC Driver:Bus 1");
		const auto set = [&](const QString& param, const QStringList& devices) {
			return strings(ok("set_midi_devices", {{"track", kick},
				{param, QJsonArray::fromStringList(devices)}})["midi"].toObject()[param]);
		};

		for (const auto* param : {"inputs", "outputs"})
		{
			const auto connected = [&] {
				return QString(param) == "inputs" ? midi->inputsOf(port) : midi->outputsOf(port);
			};
			QCOMPARE(set(param, {apc}), QStringList{apc});
			QCOMPARE(set(param, {iac}), QStringList{iac});
			QCOMPARE(connected(), QStringList{iac});
			QCOMPARE(set(param, {iac, apc}), (QStringList{apc, iac}));
			QCOMPARE(connected(), (QStringList{apc, iac}));
			QCOMPARE(set(param, {apc}), QStringList{apc});
			QCOMPARE(connected(), QStringList{apc});
			QCOMPARE(set(param, {}), QStringList{});
			QCOMPARE(connected(), QStringList{});
		}
	}

	void setMidiDevicesKeepsMissingList()
	{
		auto* midi = useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		auto* port = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0])->midiPort();
		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{"APC Key 25:APC Key 25"}},
			{"outputs", QJsonArray{"IAC Driver:Bus 1"}}});
		ok("set_midi_devices", {{"track", kick}, {"outputs", QJsonArray{"APC Key 25:APC Key 25"}}});
		QCOMPARE(midi->inputsOf(port), QStringList{"APC Key 25:APC Key 25"});
		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{}}});
		QCOMPARE(midi->outputsOf(port), QStringList{"APC Key 25:APC Key 25"});
		QCOMPARE(midiOf(kick)["outputs"].toArray(), QJsonArray{"APC Key 25:APC Key 25"});
	}

	void setMidiDevicesSendsToOutput()
	{
		auto* midi = useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		auto* port = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0])->midiPort();
		ok("set_midi_devices", {{"track", kick}, {"outputs", QJsonArray{"IAC Driver:Bus 1"}}});
		port->processOutEvent(MidiEvent(MidiNoteOn, 0, 60, 100));
		const auto sent = midi->sent();
		QCOMPARE(sent.size(), std::size_t{1});
		QCOMPARE(sent[0].device, QString("IAC Driver:Bus 1"));
		QCOMPARE(sent[0].event.key(), 60);
	}

	void setMidiDevicesLeavesSwitchesOn()
	{
		useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		auto midi = ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{"IAC Driver:Bus 1"}},
			{"outputs", QJsonArray{"IAC Driver:Bus 1"}}})["midi"].toObject();
		QCOMPARE(midi["receive"].toBool(), true);
		QCOMPARE(midi["send"].toBool(), true);
		midi = ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{}},
			{"outputs", QJsonArray{}}})["midi"].toObject();
		QCOMPARE(midi["receive"].toBool(), true);
		QCOMPARE(midi["send"].toBool(), true);
		QCOMPARE(midi["inputs"].toArray(), QJsonArray{});
	}

	void setMidiDevicesErrors()
	{
		useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{"IAC Driver:Bus 1"}}});
		Engine::projectJournal()->clearJournal();

		auto error = failMidiDevices(kick, {});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data, (QJsonObject{{"reason", "no_params"}}));

		error = failMidiDevices(kick, {{"inputs", QJsonArray{"APC Key 25:APC Key 25"}}, {"outputs", QJsonArray{"x", 3}}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data, (QJsonObject{{"reason", "bad_value"}, {"param", "outputs"}, {"index", 1}}));

		error = failMidiDevices(kick, {{"outputs", QJsonArray{"APC Key 25:APC Key 25"}},
			{"inputs", QJsonArray{"APC Key 25:APC Key 25", "apc key 25:apc key 25"}}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.message, QString("There is no MIDI input device named 'apc key 25:apc key 25'."));
		QCOMPARE(error.data, (QJsonObject{{"reason", "unknown_midi_device"}, {"param", "inputs"}, {"index", 1},
			{"name", "apc key 25:apc key 25"},
			{"valid", QJsonArray{"APC Key 25:APC Key 25", "IAC Driver:Bus 1", "Synth, Port 1"}}}));

		// Part of a name is not a name
		error = failMidiDevices(kick, {{"outputs", QJsonArray{"APC Key 25"}}});
		QCOMPARE(error.data["reason"].toString(), QString("unknown_midi_device"));
		QCOMPARE(error.data["param"].toString(), QString("outputs"));
		QCOMPARE(error.data["valid"].toArray(), (QJsonArray{"APC Key 25:APC Key 25", "IAC Driver:Bus 1"}));
		QCOMPARE(error.message, QString("There is no MIDI output device named 'APC Key 25'."));
	}

	void setMidiDevicesRefusesOtherTracks()
	{
		useFakeMidi();
		Track::create(Track::Type::Sample, Engine::getSong());
		Engine::projectJournal()->clearJournal();
		const auto error = fail("set_midi_devices", {{"track", "tracks/0"}, {"inputs", QJsonArray{}}});
		QCOMPARE(error.code, int{ControlError::InvalidParams});
		QCOMPARE(error.data, (QJsonObject{{"reason", "wrong_track_type"}, {"param", "track"}, {"type", "sample"}}));
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setMidiDevicesRefusesRawDriver()
	{
		const auto kick = addMidiTrack("Kick");
		auto error = failMidiDevices(kick, {{"inputs", QJsonArray{}}});
		QCOMPARE(error.code, int{ControlError::NotAllowed});
		QCOMPARE(error.data, (QJsonObject{{"reason", "no_device_list"},
			{"driver", Engine::audioEngine()->midiClientName()}}));
		QVERIFY(error.message.contains("Receive MIDI-events"));
		QVERIFY(error.message.contains("Input channel"));
		QVERIFY(error.message.contains("set_param"));

		// The params come before the driver, and the driver before the names
		QCOMPARE(failMidiDevices(kick, {}).data["reason"].toString(), QString("no_params"));
		QCOMPARE(failMidiDevices(kick, {{"inputs", QJsonArray{true}}}).data["reason"].toString(), QString("bad_value"));
		QCOMPARE(failMidiDevices(kick, {{"inputs", QJsonArray{"No such device"}}}).data["reason"].toString(),
			QString("no_device_list"));
	}

	void setMidiDevicesIsOneUndoStep()
	{
		auto* midi = useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		auto* port = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0])->midiPort();
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto iac = QString("IAC Driver:Bus 1");
		const auto empty = midiOf(kick);
		// A device step does not load the instrument again, as a track step does
		const auto instrument = QPointer<Instrument>{
			dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0])->instrument()};

		// Both lists, while both switches are off
		const auto both = ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{apc}},
			{"outputs", QJsonArray{iac}}})["midi"].toObject();
		ok("undo");
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(midiOf(kick), empty);
		QCOMPARE(midi->inputsOf(port), QStringList{});
		QCOMPARE(midi->outputsOf(port), QStringList{});
		ok("redo");
		QCOMPARE(midiOf(kick), both);
		QCOMPARE(midi->inputsOf(port), QStringList{apc});
		QCOMPARE(midi->outputsOf(port), QStringList{iac});

		// Replace, then remove
		Engine::projectJournal()->clearJournal();
		const auto replaced = ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{iac}}})["midi"].toObject();
		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{}}});
		ok("undo");
		QCOMPARE(midiOf(kick), replaced);
		QCOMPARE(midi->inputsOf(port), QStringList{iac});
		ok("undo");
		QCOMPARE(midiOf(kick), both);
		QCOMPARE(midi->inputsOf(port), QStringList{apc});
		QVERIFY(!Engine::projectJournal()->canUndo());
		QVERIFY(!instrument.isNull());
	}

	void setMidiDevicesWithNoChangeTakesNoStep()
	{
		useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		const auto apc = QString("APC Key 25:APC Key 25");
		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{apc}}});
		Engine::projectJournal()->clearJournal();
		QTemporaryDir dir;
		ok("save_project", {{"path", dir.filePath("song.mmp")}});
		QVERIFY(!Engine::getSong()->isModified());

		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{apc, apc}}, {"outputs", QJsonArray{}}});
		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{apc}}});
		QVERIFY(!Engine::projectJournal()->canUndo());
		QVERIFY(!Engine::getSong()->isModified());

		// A repeated name is one name, and the change is one step
		ok("set_midi_devices", {{"track", kick}, {"outputs", QJsonArray{apc, apc}}});
		QCOMPARE(midiOf(kick)["outputs"].toArray(), QJsonArray{apc});
		QVERIFY(Engine::getSong()->isModified());
		ok("undo");
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(midiOf(kick)["outputs"].toArray(), QJsonArray{});
	}

	void setMidiDevicesUndoMixesWithClipSteps()
	{
		useFakeMidi();
		const auto kick = addMidiTrack("Kick");
		auto* track = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0]);
		const auto knob = ok("set_param", {{"knob", kick + "/knobs/\"MIDI\"/\"Base velocity\""},
			{"value", 90}})["handle"].toString();
		Engine::projectJournal()->clearJournal();
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto iac = QString("IAC Driver:Bus 1");
		const auto inputs = [&] { return strings(midiOf(kick)["inputs"]); };

		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{apc}}});
		ok("add_midi_clip", {{"track", kick}, {"start", 0}});
		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{iac}}});
		ok("add_midi_clip", {{"track", kick}, {"start", 192}});

		ok("undo");
		QCOMPARE(track->numOfClips(), 1);
		QCOMPARE(inputs(), QStringList{iac});
		ok("undo");
		QCOMPARE(inputs(), QStringList{apc});
		QCOMPARE(track->numOfClips(), 1);
		ok("undo");
		QCOMPARE(track->numOfClips(), 0);
		QCOMPARE(inputs(), QStringList{apc});
		ok("undo");
		QCOMPARE(inputs(), QStringList{});
		QVERIFY(!Engine::projectJournal()->canUndo());

		ok("redo");
		QCOMPARE(inputs(), QStringList{apc});
		QCOMPARE(track->numOfClips(), 0);
		ok("redo");
		QCOMPARE(track->numOfClips(), 1);
		ok("redo");
		QCOMPARE(inputs(), QStringList{iac});
		ok("redo");
		QCOMPARE(track->numOfClips(), 2);

		// The undo of a clip step loads the track again, but the knob handle of the MIDI port still works
		QCOMPARE(ok("set_param", {{"knob", knob}, {"value", 80}})["value"].toInt(), 80);
		QCOMPARE(track->midiPort()->baseVelocity(), 80);
	}

	void setMidiDevicesWithAutomaticDevice()
	{
		auto* midi = useFakeMidi();
		const auto apc = QString("APC Key 25:APC Key 25");
		setAutomaticDevice(apc);
		const auto kick = addMidiTrack("Kick");
		const auto acid = addMidiTrack("Acid");
		auto* kickTrack = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0]);
		auto* acidTrack = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[1]);
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmp");

		// The focus gives the automatic device. It is not a choice.
		kickTrack->autoAssignMidiDevice(true);
		Engine::projectJournal()->clearJournal();
		auto midiKick = midiOf(kick);
		QCOMPARE(midiKick["automatic_input"].toString(), apc);
		QCOMPARE(midiKick["inputs"].toArray(), QJsonArray{});
		QCOMPARE(savedDevices(file)["Kick"], (QStringList{"", ""}));

		// A choice of the automatic device is a change
		midiKick = ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{apc}}})["midi"].toObject();
		QCOMPARE(midiKick["inputs"].toArray(), QJsonArray{apc});
		QCOMPARE(midiKick["automatic_input"].toString(), apc);
		QVERIFY(Engine::projectJournal()->canUndo());
		QCOMPARE(savedDevices(file)["Kick"], (QStringList{apc, ""}));

		// The choice stays when the focus moves
		acidTrack->autoAssignMidiDevice(true);
		QCOMPARE(midiOf(kick)["inputs"].toArray(), QJsonArray{apc});
		QVERIFY(midiOf(kick)["automatic_input"].isNull());
		QCOMPARE(midiOf(acid)["automatic_input"].toString(), apc);
		QCOMPARE(midi->inputsOf(kickTrack->midiPort()), QStringList{apc});
		auto saved = savedDevices(file);
		QCOMPARE(saved["Kick"], (QStringList{apc, ""}));
		QCOMPARE(saved["Acid"], (QStringList{"", ""}));

		// The removal of the choice while the track has the focus leaves the connection
		kickTrack->autoAssignMidiDevice(true);
		Engine::projectJournal()->clearJournal();
		midiKick = ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{}}})["midi"].toObject();
		QCOMPARE(midiKick["inputs"].toArray(), QJsonArray{});
		QCOMPARE(midiKick["automatic_input"].toString(), apc);
		QCOMPARE(midi->inputsOf(kickTrack->midiPort()), QStringList{apc});
		QCOMPARE(savedDevices(file)["Kick"], (QStringList{"", ""}));

		// It goes when the focus moves
		acidTrack->autoAssignMidiDevice(true);
		QCOMPARE(midi->inputsOf(kickTrack->midiPort()), QStringList{});
		QCOMPARE(savedDevices(file)["Kick"], (QStringList{"", ""}));
		ok("undo");
		QCOMPARE(midiOf(kick)["inputs"].toArray(), QJsonArray{apc});
		QCOMPARE(midi->inputsOf(kickTrack->midiPort()), QStringList{apc});
	}

	void setMidiDevicesKeepsCommaNameAfterLoad()
	{
		auto* midi = useFakeMidi();
		const auto synth = QString("Synth, Port 1");
		const auto iac = QString("IAC Driver:Bus 1");
		const auto kick = addMidiTrack("Kick");
		ok("set_midi_devices", {{"track", kick}, {"inputs", QJsonArray{synth, iac}}});
		QTemporaryDir dir;
		const auto file = dir.filePath("song.mmp");
		QCOMPARE(savedDevices(file)["Kick"], (QStringList{iac + "," + synth, ""}));

		Engine::getSong()->loadProject(file);
		QCOMPARE(strings(midiOf("tracks/0")["inputs"]), (QStringList{iac, synth}));
		auto* track = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks()[0]);
		QCOMPARE(midi->inputsOf(track->midiPort()), (QStringList{iac, synth}));
		auto notes = QSignalSpy(track, &InstrumentTrack::midiNoteOn);
		midi->receive(synth, MidiEvent(MidiNoteOn, 0, 60, 100));
		midi->receive(synth, MidiEvent(MidiNoteOff, 0, 60, 0));
		QCOMPARE(notes.count(), 1);
	}

	void setMidiDevicesOfPatternEditorRow()
	{
		useFakeMidi();
		addPatternTrack("Beat");
		addPatternRow("Kick");
		const auto row = QString("pattern_editor/\"Kick\"");
		const auto entry = ok("set_midi_devices", {{"track", row}, {"inputs", QJsonArray{"APC Key 25:APC Key 25"}}});
		QCOMPARE(entry["path"].toString(), row);
		QCOMPARE(entry["container"].toString(), QString("pattern_editor"));
		QCOMPARE(entry["midi"].toObject()["inputs"].toArray(), QJsonArray{"APC Key 25:APC Key 25"});
		const auto listed = ok("list_tracks", {{"track", row}})["tracks"].toArray()[0].toObject();
		QCOMPARE(listed["midi"], entry["midi"]);

		const auto error = fail("set_midi_devices", {{"track", "tracks/\"Beat\""}, {"inputs", QJsonArray{}}});
		QCOMPARE(error.data, (QJsonObject{{"reason", "wrong_track_type"}, {"param", "track"}, {"type", "pattern"}}));
	}

	// -----------------------------------------------------------------------
	// Controller Rack
	// -----------------------------------------------------------------------

	//! The six LFO knobs with their default values, as list_controllers gives them
	static QJsonObject defaultLfoKnobs()
	{
		return {
			{"Base value", 0.5},
			{"Oscillator speed", 2.0},
			{"Oscillator amount", 1.0},
			{"Oscillator phase", 0.0},
			{"Oscillator waveform", "Sine"},
			{"Frequency Multiplier", "1x"},
		};
	}

	void addAndListController()
	{
		const auto added = ok("add_controller", {{"name", "Wobble"}});
		QCOMPARE(added["name"].toString(), QString("Wobble"));
		QCOMPARE(added["path"].toString(), QString("controllers/\"Wobble\""));
		QCOMPARE(added["index"].toInt(), 0);
		QVERIFY(added["handle"].toString().contains(":controller:"));
		QCOMPARE(added["knobs"].toObject(), defaultLfoKnobs());
		QCOMPARE(added["targets"].toArray(), QJsonArray{});

		const auto& controllers = Engine::getSong()->controllers();
		QCOMPARE(controllers.size(), std::size_t{1});
		QCOMPARE(controllers[0]->type(), Controller::ControllerType::Lfo);
		QCOMPARE(controllers[0]->name(), QString("Wobble"));
		QVERIFY(Engine::getSong()->isModified());
		// Rack edits cannot be undone and leave no undo steps
		QVERIFY(!Engine::projectJournal()->canUndo());

		const auto list = ok("list_controllers")["controllers"].toArray();
		QCOMPARE(list, QJsonArray{added});
		QCOMPARE(ok("list_controllers", {{"controller", added["handle"]}})["controllers"].toArray(), list);
		QCOMPARE(ok("list_controllers", {{"controller", "controllers/0"}})["controllers"].toArray(), list);
	}

	void listParamsOfController()
	{
		const auto lfo = ok("add_controller", {{"name", "Wobble"}});
		const auto listed = ok("list_params", {{"target", "controllers/\"Wobble\""}});
		QCOMPARE(listed["target"].toObject()["path"].toString(), QString("controllers/\"Wobble\""));
		QCOMPARE(listed["target"].toObject()["handle"], lfo["handle"]);
		QCOMPARE(listed["groups"].toArray(), QJsonArray{});
		auto paths = QStringList{};
		for (const auto& knob : listed["knobs"].toArray()) { paths << knob.toObject()["path"].toString(); }
		QCOMPARE(paths, (QStringList{
			"controllers/\"Wobble\"/knobs/\"Base value\"",
			"controllers/\"Wobble\"/knobs/\"Oscillator speed\"",
			"controllers/\"Wobble\"/knobs/\"Oscillator amount\"",
			"controllers/\"Wobble\"/knobs/\"Oscillator phase\"",
			"controllers/\"Wobble\"/knobs/\"Oscillator waveform\"",
			"controllers/\"Wobble\"/knobs/\"Frequency Multiplier\"",
		}));
		QCOMPARE(ok("list_params", {{"target", lfo["handle"]}})["knobs"].toArray(), listed["knobs"].toArray());

		const auto knob = [&](const QString& name) {
			return ok("list_params", {{"target", QString("controllers/\"Wobble\"/knobs/\"%1\"").arg(name)}})
				["knobs"].toArray()[0].toObject();
		};
		const auto speed = knob("Oscillator speed");
		QCOMPARE(speed["unit"].toString(), QString("s"));
		QVERIFY(speed["description"].toString().contains("not its frequency"));
		QCOMPARE(knob("Oscillator waveform")["options"].toArray(), (QJsonArray{"Sine", "Triangle", "Saw", "Square",
			"Moog saw", "Exponential", "White noise"}));
		QCOMPARE(knob("Frequency Multiplier")["options"].toArray(), (QJsonArray{"1x", "100x", "1/100x"}));
	}

	void setParamOnLfoKnobByPathAndHandle()
	{
		auto* lfo = dynamic_cast<LfoController*>(Controller::create(Controller::ControllerType::Lfo, Engine::getSong()));
		Engine::getSong()->addController(lfo);
		lfo->setName("Wobble");
		Engine::projectJournal()->clearJournal();
		const auto speedPath = QString("controllers/\"Wobble\"/knobs/\"Oscillator speed\"");

		auto result = ok("set_param", {{"knob", speedPath}, {"value", 0.5}});
		QCOMPARE(result["path"].toString(), speedPath);
		QCOMPARE(result["value"].toDouble(), 0.5);
		// A knob change of an LFO is one undo step, as in the GUI
		QVERIFY(Engine::projectJournal()->canUndo());

		result = ok("set_param", {{"knob", result["handle"]}, {"value", 4}});
		QCOMPARE(result["path"].toString(), speedPath);
		QCOMPARE(result["value"].toDouble(), 4.0);

		// The waveform and the multiplier take their option names
		const auto wave = QString("controllers/\"Wobble\"/knobs/\"Oscillator waveform\"");
		QCOMPARE(ok("set_param", {{"knob", wave}, {"value", "square"}})["value"].toInt(), 3);
		QCOMPARE(ok("set_param", {{"knob", wave}, {"value", 6}})["value"].toInt(), 6);
		// "User-defined" needs a wave file, which the socket cannot load
		for (const auto& value : {QJsonValue{7}, QJsonValue{8}})
		{
			const auto error = fail("set_param", {{"knob", wave}, {"value", value}});
			QCOMPARE(error.data["reason"].toString(), QString("out_of_range"));
			QCOMPARE(error.data["max"].toDouble(), 6.0);
		}
		const auto multiplier = QString("controllers/\"Wobble\"/knobs/\"Frequency Multiplier\"");
		QCOMPARE(ok("set_param", {{"knob", multiplier}, {"value", "100x"}})["value"].toInt(), 1);

		const auto entry = ok("list_controllers")["controllers"].toArray()[0].toObject();
		QCOMPARE(entry["knobs"].toObject()["Oscillator speed"].toDouble(), 4.0);
		QCOMPARE(entry["knobs"].toObject()["Oscillator waveform"].toString(), QString("White noise"));
		QCOMPARE(entry["knobs"].toObject()["Frequency Multiplier"].toString(), QString("100x"));
	}

	void automationOfLfoKnobByPathAndHandle()
	{
		ok("add_controller", {{"name", "Wobble"}});
		const auto amount = QString("controllers/\"Wobble\"/knobs/\"Oscillator amount\"");
		const auto phase = QString("controllers/\"Wobble\"/knobs/\"Oscillator phase\"");
		const auto phaseHandle = ok("list_params", {{"target", phase}})["knobs"].toArray()[0].toObject()["handle"]
			.toString();
		addAutomationClip(addAutomationTrack("Auto"), 0);
		addAutomationClip(addAutomationTrack("Auto 2"), 0);

		auto result = ok("set_automation_targets", {{"clip", "tracks/0/clips/0"}, {"add", QJsonArray{amount}}});
		QCOMPARE(result["targets"].toArray().size(), 1);
		QCOMPARE(result["targets"].toArray()[0].toObject()["path"].toString(), amount);
		result = ok("set_automation_targets", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{phaseHandle}}});
		QCOMPARE(result["targets"].toArray()[0].toObject()["path"].toString(), phase);
		QCOMPARE(result["targets"].toArray()[0].toObject()["handle"], phaseHandle);

		const auto knob = ok("list_params", {{"target", amount}})["knobs"].toArray()[0].toObject();
		QVERIFY(knob["automated"].toBool());
		QCOMPARE(ok("get_automation", {{"clip", "tracks/0/clips/0"}})["targets"].toArray()[0].toObject()["path"]
			.toString(), amount);
	}

	void midiLinkOfLfoKnobByPathAndHandle()
	{
		useFakeMidi();
		ok("add_controller", {{"name", "Wobble"}});
		const auto speed = QString("controllers/\"Wobble\"/knobs/\"Oscillator speed\"");
		const auto base = QString("controllers/\"Wobble\"/knobs/\"Base value\"");
		const auto baseHandle = ok("list_params", {{"target", base}})["knobs"].toArray()[0].toObject()["handle"]
			.toString();

		auto result = ok("set_midi_controller", {{"knob", speed}, {"cc", 48}, {"device", "APC Key 25:APC Key 25"}});
		QCOMPARE(result["knob"].toObject()["path"].toString(), speed);
		QCOMPARE(result["controller"].toObject()["cc"].toInt(), 48);
		result = ok("set_midi_controller", {{"knob", baseHandle}, {"cc", 49}});
		QCOMPARE(result["knob"].toObject()["path"].toString(), base);

		const auto knob = ok("list_params", {{"target", speed}})["knobs"].toArray()[0].toObject();
		QVERIFY(knob["controlled"].toBool());
		QCOMPARE(knob["controller"].toObject()["kind"].toString(), QString("midi"));

		// The LFO takes its MIDI links with it
		ok("remove_controller", {{"controller", "controllers/\"Wobble\""}});
		QCOMPARE(ok("list_controllers")["controllers"].toArray(), QJsonArray{});
	}

	void repeatedControllerNamesUseIndexPaths()
	{
		const auto first = ok("add_controller", {{"name", "Wobble"}});
		// A Peak Controller is also in the rack, but not in controllers/
		if (hasEffects())
		{
			addInstrumentTrack("Kick");
			addPeak("tracks/\"Kick\"");
		}
		const auto second = ok("add_controller", {{"name", "Wobble"}});
		QCOMPARE(second["index"].toInt(), 1);
		QCOMPARE(second["path"].toString(), QString("controllers/1"));
		QCOMPARE(ok("list_controllers", {{"controller", first["handle"]}})["controllers"].toArray()[0].toObject()
			["path"].toString(), QString("controllers/0"));

		auto error = fail("list_controllers", {{"controller", "controllers/\"Wobble\""}});
		QCOMPARE(error.data["reason"].toString(), QString("ambiguous_path"));
		QVERIFY(error.message.contains("More than one controller is named \"Wobble\""));
		QCOMPARE(error.data["matches"].toArray().size(), 2);
		QCOMPARE(ok("set_param", {{"knob", "controllers/1/knobs/\"Base value\""}, {"value", 0.25}})["path"].toString(),
			QString("controllers/1/knobs/\"Base value\""));

		error = fail("list_controllers", {{"controller", "controllers/2"}});
		QCOMPARE(error.data["reason"].toString(), QString("path_not_found"));
		QCOMPARE(error.data["names"].toArray(), (QJsonArray{"Wobble", "Wobble"}));
		for (const auto* path : {"controllers/0/effects/0", "controllers/0/clips/0", "controllers/\"Wobble\"#1",
			"controllers"})
		{
			QCOMPARE(fail("list_controllers", {{"controller", path}}).data["reason"].toString(), QString("bad_address"));
		}
		QCOMPARE(fail("list_controllers", {{"controller", "controllers/0/knobs/\"Base value\""}}).data["reason"]
			.toString(), QString("wrong_object"));

		// A handle of another kind is not a controller
		addInstrumentTrack("Bass");
		const auto track = ok("list_tracks", {{"track", "tracks/\"Bass\""}})["tracks"].toArray()[0].toObject();
		QCOMPARE(fail("list_controllers", {{"controller", track["handle"]}}).data["reason"].toString(),
			QString("wrong_object"));
		const auto wrongKind = track["handle"].toString().replace(":track:", ":controller:");
		QCOMPARE(fail("list_controllers", {{"controller", wrongKind}}).data["reason"].toString(), QString("wrong_kind"));
	}

	void addControllerWithKnobs()
	{
		const auto added = ok("add_controller", {{"name", "Wobble"}, {"knobs", QJsonObject{
			{"Oscillator speed", 0.25}, {"Oscillator waveform", "Saw"}, {"Frequency Multiplier", 2}, {"Base value", 0}}}});
		auto knobs = defaultLfoKnobs();
		knobs["Oscillator speed"] = 0.25;
		knobs["Oscillator waveform"] = "Saw";
		knobs["Frequency Multiplier"] = "1/100x";
		knobs["Base value"] = 0.0;
		QCOMPARE(added["knobs"].toObject(), knobs);
		QVERIFY(!Engine::projectJournal()->canUndo());

		// A wrong value adds nothing
		const auto failAdd = [&](const QJsonValue& values) {
			const auto error = fail("add_controller", {{"name", "Bad"}, {"knobs", values}});
			[&] { QCOMPARE(Engine::getSong()->controllers().size(), std::size_t{1}); }();
			[&] { QCOMPARE(error.data["param"].toString(), QString("knobs")); }();
			return error;
		};
		auto error = failAdd(QJsonObject{{"Oscillator speed", 0.5}, {"Oscillator amount", 5}});
		QCOMPARE(error.data["reason"].toString(), QString("out_of_range"));
		QCOMPARE(error.data["knob"].toString(), QString("Oscillator amount"));
		QVERIFY(error.message.startsWith("knobs[\"Oscillator amount\"]: "));
		error = failAdd(QJsonObject{{"Oscillator waveform", "User-defined"}});
		QCOMPARE(error.data["reason"].toString(), QString("unknown_option"));
		error = failAdd(QJsonObject{{"Speed", 1}});
		QCOMPARE(error.data["reason"].toString(), QString("unknown_knob"));
		QCOMPARE(error.data["names"].toArray().size(), 6);
		QCOMPARE(failAdd(QJsonArray{}).data["reason"].toString(), QString("bad_value"));
		for (const auto& name : {QJsonValue{""}, QJsonValue{" "}, QJsonValue{3}})
		{
			fail("add_controller", {{"name", name}});
		}
		fail("add_controller", {});
		QCOMPARE(Engine::getSong()->controllers().size(), std::size_t{1});
	}

	void renameController()
	{
		const auto added = ok("add_controller", {{"name", "Wobble"}});
		Engine::projectJournal()->clearJournal();
		const auto renamed = ok("rename_controller", {{"controller", "controllers/\"Wobble\""}, {"name", "Sweep"}});
		QCOMPARE(renamed["old_name"].toString(), QString("Wobble"));
		QCOMPARE(renamed["name"].toString(), QString("Sweep"));
		QCOMPARE(renamed["path"].toString(), QString("controllers/\"Sweep\""));
		QCOMPARE(renamed["handle"], added["handle"]);
		QCOMPARE(Engine::getSong()->controllers()[0]->name(), QString("Sweep"));
		QVERIFY(!Engine::projectJournal()->canUndo());

		QCOMPARE(fail("rename_controller", {{"controller", "controllers/0"}, {"name", " "}}).data["reason"].toString(),
			QString("bad_value"));
		QCOMPARE(fail("rename_controller", {{"controller", "controllers/\"Wobble\""}, {"name", "X"}}).data["reason"]
			.toString(), QString("path_not_found"));
	}

	void linkedKnobNamesItsLfo()
	{
		auto* bass = addInstrumentTrack("Bass");
		const auto lfo = ok("add_controller", {{"name", "Wobble"}});
		linkInLmms(bass->volumeModel(), Engine::getSong()->controllers()[0]);
		const auto expected = QJsonObject{{"kind", "lfo"}, {"name", "Wobble"}, {"handle", lfo["handle"]},
			{"path", "controllers/\"Wobble\""}};

		const auto knob = ok("list_params", {{"target", "tracks/\"Bass\"/knobs/\"Volume\""}})["knobs"].toArray()[0]
			.toObject();
		QCOMPARE(knob["controller"].toObject(), expected);
		const auto error = fail("set_param", {{"knob", "tracks/\"Bass\"/knobs/\"Volume\""}, {"value", 50}});
		QCOMPARE(error.data["controller"].toObject(), expected);

		const auto targets = ok("list_controllers")["controllers"].toArray()[0].toObject()["targets"].toArray();
		QCOMPARE(targets.size(), 1);
		QCOMPARE(targets[0].toObject()["path"].toString(), QString("tracks/\"Bass\"/knobs/\"Volume\""));
	}

	void removeControllerCutsLinksAndListsAutomation()
	{
		auto* bass = addInstrumentTrack("Bass");
		const auto lfo = ok("add_controller", {{"name", "Wobble"}});
		ok("add_controller", {{"name", "Other"}});
		auto* controller = Engine::getSong()->controllers()[0];
		linkInLmms(bass->volumeModel(), controller);
		linkInLmms(bass->panningModel(), controller);
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		ok("set_automation_targets", {{"clip", "tracks/1/clips/0"},
			{"add", QJsonArray{"controllers/\"Wobble\"/knobs/\"Oscillator speed\""}}});
		addAutomationClip(addAutomationTrack("Auto 2"), 0);
		Engine::projectJournal()->clearJournal();

		const auto result = ok("remove_controller", {{"controller", lfo["handle"]}});
		QCOMPARE(result["removed"].toObject(), (QJsonObject{{"handle", lfo["handle"]},
			{"path", "controllers/\"Wobble\""}, {"name", "Wobble"}}));
		auto targets = QStringList{};
		for (const auto& target : result["targets"].toArray()) { targets << target.toObject()["path"].toString(); }
		QCOMPARE(targets, (QStringList{"tracks/\"Bass\"/knobs/\"Panning\"", "tracks/\"Bass\"/knobs/\"Volume\""}));
		QCOMPARE(result["automation_to_check"].toArray().size(), 1);
		QCOMPARE(result["automation_to_check"].toArray()[0].toObject()["path"].toString(),
			QString("tracks/\"Auto\"/clips/0"));

		QCOMPARE(Engine::getSong()->controllers().size(), std::size_t{1});
		QVERIFY(!bass->volumeModel()->controllerConnection());
		QVERIFY(!bass->panningModel()->controllerConnection());
		QVERIFY(clip->objects().empty());
		QVERIFY(!Engine::projectJournal()->canUndo());
		QCOMPARE(fail("list_controllers", {{"controller", lfo["handle"]}}).data["reason"].toString(),
			QString("not_found"));
		// The other LFO is now controllers/0
		QCOMPARE(ok("list_controllers")["controllers"].toArray()[0].toObject()["index"].toInt(), 0);
	}

	void summaryListsControllers()
	{
		QCOMPARE(ok("get_project_summary")["controllers"].toArray(), QJsonArray{});
		const auto lfo = ok("add_controller", {{"name", "Wobble"}});
		QCOMPARE(ok("get_project_summary")["controllers"].toArray(), (QJsonArray{QJsonObject{
			{"handle", lfo["handle"]}, {"path", "controllers/\"Wobble\""}, {"name", "Wobble"}, {"kind", "lfo"}}}));
	}

	//! The paths of the knobs that list_controllers gives as targets of an LFO
	QStringList lfoTargets(const QString& lfo)
	{
		auto paths = QStringList{};
		const auto entry = ok("list_controllers", {{"controller", lfo}})["controllers"].toArray()[0].toObject();
		for (const auto& target : entry["targets"].toArray()) { paths << target.toObject()["path"].toString(); }
		return paths;
	}

	//! set_controller_targets links knobs to a rack LFO and unlinks them, also a
	//! knob of another LFO. No undo step.
	void setControllerTargetsWithRackLfo()
	{
		auto* bass = addInstrumentTrack("Bass");
		const auto master = ok("add_controller", {{"name", "Master LFO"}});
		ok("add_controller", {{"name", "Drift LFO"}});
		auto* masterLfo = Engine::getSong()->controllers()[0];
		auto* driftLfo = Engine::getSong()->controllers()[1];
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto amount = QString("controllers/\"Master LFO\"/knobs/\"Oscillator amount\"");
		Engine::projectJournal()->clearJournal();

		auto result = ok("set_controller_targets", {{"controller", master["handle"]}, {"add", QJsonArray{volume}}});
		QCOMPARE(result["controller"].toObject(),
			(QJsonObject{{"handle", master["handle"]}, {"path", "controllers/\"Master LFO\""}}));
		QCOMPARE(result["linked"].toInt(), 1);
		QCOMPARE(result["unlinked"].toInt(), 0);
		QCOMPARE(result["replaced"].toArray(), QJsonArray{});
		QCOMPARE(result["targets"].toArray().size(), 1);
		QCOMPARE(result["targets"].toArray()[0].toObject()["path"].toString(), volume);
		QCOMPARE(bass->volumeModel()->controllerConnection()->getController(), masterLfo);

		// Drift LFO -> Master LFO "Oscillator amount" -> bass volume
		result = ok("set_controller_targets", {{"controller", "controllers/\"Drift LFO\""}, {"add", QJsonArray{amount}}});
		QCOMPARE(result["linked"].toInt(), 1);
		QCOMPARE(controllerPath(amount), QString("controllers/\"Drift LFO\""));
		QCOMPARE(lfoTargets("controllers/\"Drift LFO\""), QStringList{amount});
		QCOMPARE(lfoTargets("controllers/\"Master LFO\""), QStringList{volume});
		QVERIFY(!Engine::projectJournal()->canUndo());

		// A knob that is already linked is no change
		result = ok("set_controller_targets", {{"controller", master["path"]}, {"add", QJsonArray{volume}}});
		QCOMPARE(result["linked"].toInt(), 0);
		QCOMPARE(masterLfo->connectionCount(), 1);

		result = ok("set_controller_targets", {{"controller", "controllers/1"}, {"remove", QJsonArray{amount}}});
		QCOMPARE(result["unlinked"].toInt(), 1);
		QCOMPARE(result["targets"].toArray(), QJsonArray{});
		QCOMPARE(driftLfo->connectionCount(), 0);
		QCOMPARE(controllerPath(amount), QString{});
		QCOMPARE(reason(fail("set_controller_targets", {{"controller", "controllers/1"},
			{"remove", QJsonArray{amount}}})), QString("target_not_found"));
	}

	//! The loop check follows the links of rack LFOs and of Peak Controllers. The
	//! replace rule is the same as for a Peak Controller, MIDI included.
	void setControllerTargetsLfoLoopsAndReplace()
	{
		auto* bass = addInstrumentTrack("Bass");
		ok("add_controller", {{"name", "Master LFO"}});
		ok("add_controller", {{"name", "Drift LFO"}});
		auto* masterLfo = Engine::getSong()->controllers()[0];
		const auto master = QString("controllers/\"Master LFO\"");
		const auto drift = QString("controllers/\"Drift LFO\"");
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto panning = QString("tracks/\"Bass\"/knobs/\"Panning\"");

		// An LFO linked to its own knob
		auto error = fail("set_controller_targets", {{"controller", master}, {"add", QJsonArray{master + "/knobs/\"Base value\""}}});
		QCOMPARE(reason(error), QString("controller_loop"));
		// A loop through another LFO
		ok("set_controller_targets", {{"controller", drift}, {"add", QJsonArray{master + "/knobs/\"Oscillator amount\""}}});
		error = fail("set_controller_targets", {{"controller", master}, {"add", QJsonArray{drift + "/knobs/\"Oscillator speed\""}}});
		QCOMPARE(reason(error), QString("controller_loop"));
		// A MIDI link is replaced only with replace
		auto* midi = Controller::create(Controller::ControllerType::Midi, Engine::getSong());
		bass->panningModel()->setControllerConnection(new ControllerConnection(midi));
		error = fail("set_controller_targets", {{"controller", master}, {"add", QJsonArray{panning}}});
		QCOMPARE(reason(error), QString("already_controlled"));
		QCOMPARE(error.data["controller"].toObject()["kind"].toString(), QString("midi"));
		auto result = ok("set_controller_targets", {{"controller", master}, {"add", QJsonArray{panning}}, {"replace", true}});
		QCOMPARE(result["replaced"].toArray().size(), 1);
		QCOMPARE(result["replaced"].toArray()[0].toObject()["controller"].toObject()["kind"].toString(), QString("midi"));
		QCOMPARE(bass->panningModel()->controllerConnection()->getController(), masterLfo);

		// A knob of another LFO
		ok("set_controller_targets", {{"controller", master}, {"add", QJsonArray{volume}}});
		error = fail("set_controller_targets", {{"controller", drift}, {"add", QJsonArray{volume}}});
		QCOMPARE(reason(error), QString("already_controlled"));
		QCOMPARE(error.data["controller"].toObject()["path"].toString(), master);

		if (!hasEffects()) { return; }
		// Peak -> LFO knob and LFO -> Peak knob
		addPeak("tracks/\"Bass\"");
		const auto peak = QString("tracks/\"Bass\"/effects/\"Peak Controller\"");
		ok("set_controller_targets", {{"controller", peak}, {"add", QJsonArray{master + "/knobs/\"Base value\""}}});
		QCOMPARE(controllerPath(master + "/knobs/\"Base value\""), peak);
		error = fail("set_controller_targets", {{"controller", master}, {"add", QJsonArray{peak + "/knobs/\"Attack\""}}});
		QCOMPARE(reason(error), QString("controller_loop"));
		ok("set_controller_targets", {{"controller", drift}, {"add", QJsonArray{peak + "/knobs/\"Attack\""}}});
		QCOMPARE(controllerPath(peak + "/knobs/\"Attack\""), drift);
		// Peak -> Drift LFO would close the loop Drift LFO -> Peak
		error = fail("set_controller_targets", {{"controller", peak}, {"add", QJsonArray{drift + "/knobs/\"Base value\""}}});
		QCOMPARE(reason(error), QString("controller_loop"));
	}

	//! LMMS saves an LFO link as a place in the list of controllers. A socket undo
	//! of an unrelated edit links the knob to its LFO again, also when the list
	//! changed after the step, and leaves no old connection.
	void lfoLinksStayAfterSocketUndo()
	{
		auto* bass = addInstrumentTrack("Bass");
		ok("add_controller", {{"name", "First LFO"}});
		ok("add_controller", {{"name", "Master LFO"}});
		ok("add_controller", {{"name", "Drift LFO"}});
		auto* masterLfo = Engine::getSong()->controllers()[1];
		auto* driftLfo = Engine::getSong()->controllers()[2];
		const auto amount = QString("controllers/\"Master LFO\"/knobs/\"Oscillator amount\"");
		ok("set_controller_targets", {{"controller", "controllers/\"Master LFO\""},
			{"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Volume\""}}});
		ok("set_controller_targets", {{"controller", "controllers/\"Drift LFO\""}, {"add", QJsonArray{amount}}});
		Engine::projectJournal()->clearJournal();

		// The step saves the track with its link to the second controller
		ok("rename_track", {{"track", "tracks/\"Bass\""}, {"name", "Bass 2"}});
		ok("remove_controller", {{"controller", "controllers/\"First LFO\""}});
		ok("add_controller", {{"name", "Third LFO"}});
		auto* thirdLfo = Engine::getSong()->controllers()[2];

		ok("undo");
		QCOMPARE(bass->name(), QString("Bass"));
		QVERIFY(bass->volumeModel()->controllerConnection());
		QCOMPARE(bass->volumeModel()->controllerConnection()->getController(), masterLfo);
		QCOMPARE(masterLfo->connectionCount(), 1);
		QCOMPARE(thirdLfo->connectionCount(), 0);
		QCOMPARE(controllerPath(amount), QString("controllers/\"Drift LFO\""));
		QCOMPARE(driftLfo->connectionCount(), 1);

		ok("redo");
		QCOMPARE(bass->name(), QString("Bass 2"));
		QCOMPARE(bass->volumeModel()->controllerConnection()->getController(), masterLfo);
		QCOMPARE(masterLfo->connectionCount(), 1);
		QCOMPARE(thirdLfo->connectionCount(), 0);
	}

	//! An undo of an older step on a knob that is not linked now does not make a
	//! stale LFO link again
	void socketUndoCutsStaleLfoLink()
	{
		auto* bass = addInstrumentTrack("Bass");
		ok("add_controller", {{"name", "Master LFO"}});
		auto* masterLfo = Engine::getSong()->controllers()[0];
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		ok("set_controller_targets", {{"controller", "controllers/0"}, {"add", QJsonArray{volume}}});
		Engine::projectJournal()->clearJournal();
		ok("rename_track", {{"track", "tracks/\"Bass\""}, {"name", "Bass 2"}});
		ok("set_controller_targets", {{"controller", "controllers/0"},
			{"remove", QJsonArray{"tracks/\"Bass 2\"/knobs/\"Volume\""}}});

		ok("undo");
		QVERIFY(!bass->volumeModel()->controllerConnection());
		QCOMPARE(masterLfo->connectionCount(), 0);
	}

	//! remove_effect keeps the LFO links of the knobs of the effect, so that an undo makes them again
	void lfoLinksOfRemovedEffectComeBackAfterUndo()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		addInstrumentTrack("Bass");
		ok("add_controller", {{"name", "Master LFO"}});
		auto* masterLfo = Engine::getSong()->controllers()[0];
		const auto amp = addEffect("tracks/\"Bass\"", "amplifier");
		const auto knob = amp["path"].toString() + "/knobs/\"Volume\"";
		ok("set_controller_targets", {{"controller", "controllers/0"}, {"add", QJsonArray{knob}}});
		Engine::projectJournal()->clearJournal();

		ok("remove_effect", {{"effect", amp["path"]}});
		QCOMPARE(masterLfo->connectionCount(), 0);
		ok("undo");
		QCOMPARE(controllerPath(knob), QString("controllers/\"Master LFO\""));
		QCOMPARE(masterLfo->connectionCount(), 1);
		ok("redo");
		QCOMPARE(masterLfo->connectionCount(), 0);
		ok("undo");
		QCOMPARE(controllerPath(knob), QString("controllers/\"Master LFO\""));
		QCOMPARE(masterLfo->connectionCount(), 1);
	}

	void listParamsGivesSyncInBeats()
	{
		auto* speed = dynamic_cast<TempoSyncKnobModel*>(wobbleKnob("Oscillator speed"));
		QVERIFY(speed);
		auto knob = listedKnob(WobbleSpeed);
		QVERIFY(knob.contains("sync"));
		QVERIFY(knob["sync"].isNull());
		QVERIFY(!listedKnob("controllers/\"Wobble\"/knobs/\"Base value\"").contains("sync"));

		speed->setSyncMode(TempoSyncKnobModel::SyncMode::QuarterNote);
		QCOMPARE(listedKnob(WobbleSpeed)["sync"].toDouble(), 1.0);
		speed->setSyncMode(TempoSyncKnobModel::SyncMode::DoubleWholeNote);
		QCOMPARE(listedKnob(WobbleSpeed)["sync"].toDouble(), 8.0);
		speed->setSyncMode(TempoSyncKnobModel::SyncMode::ThirtysecondNote);
		QCOMPARE(listedKnob(WobbleSpeed)["sync"].toDouble(), 0.125);
		speed->getCustomMeterModel().setNumerator(3);
		speed->getCustomMeterModel().setDenominator(16);
		speed->setSyncMode(TempoSyncKnobModel::SyncMode::Custom);
		QCOMPARE(listedKnob(WobbleSpeed)["sync"].toDouble(), 0.1875);
	}

	void setParamSyncSetsANoteLength()
	{
		auto* speed = dynamic_cast<TempoSyncKnobModel*>(wobbleKnob("Oscillator speed"));
		Engine::getSong()->setTempo(120);
		Engine::projectJournal()->clearJournal();

		// 1 beat at 120 BPM is 0.5 s
		auto knob = ok("set_param", {{"knob", WobbleSpeed}, {"sync", 1}});
		QCOMPARE(knob["sync"].toDouble(), 1.0);
		QCOMPARE(knob["value"].toDouble(), 0.5);
		QCOMPARE(knob["path"].toString(), QString(WobbleSpeed));
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::QuarterNote);

		knob = ok("set_param", {{"knob", WobbleSpeed}, {"sync", 4}});
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::WholeNote);
		QCOMPARE(knob["value"].toDouble(), 2.0);

		// A length that is not a fixed mode is Custom n/d of a beat
		knob = ok("set_param", {{"knob", WobbleSpeed}, {"sync", 0.1875}});
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::Custom);
		QCOMPARE(speed->getCustomMeterModel().getNumerator(), 3);
		QCOMPARE(speed->getCustomMeterModel().getDenominator(), 16);
		QCOMPARE(knob["sync"].toDouble(), 0.1875);
		QCOMPARE(knob["value"].toDouble(), 0.09375);

		knob = ok("set_param", {{"knob", WobbleSpeed}, {"sync", 0.3333}});
		QCOMPARE(speed->getCustomMeterModel().getNumerator(), 1);
		QCOMPARE(speed->getCustomMeterModel().getDenominator(), 3);
		QCOMPARE(knob["sync"].toDouble(), 1. / 3.);

		knob = ok("set_param", {{"knob", WobbleSpeed}, {"sync", 32}});
		QCOMPARE(speed->getCustomMeterModel().getNumerator(), 32);
		QCOMPARE(speed->getCustomMeterModel().getDenominator(), 1);
		QCOMPARE(knob["value"].toDouble(), 16.0);

		// null stops sync and keeps the value
		knob = ok("set_param", {{"knob", WobbleSpeed}, {"sync", QJsonValue::Null}});
		QVERIFY(knob["sync"].isNull());
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::None);
		QCOMPARE(knob["value"].toDouble(), 16.0);
		QVERIFY(!knob.contains("sync_stopped"));

		// Each edit is one undo step
		ok("undo");
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::Custom);
		QCOMPARE(speed->getCustomMeterModel().getNumerator(), 32);
		ok("undo");
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::Custom);
		QCOMPARE(speed->getCustomMeterModel().getNumerator(), 1);
		QCOMPARE(speed->getCustomMeterModel().getDenominator(), 3);
		ok("undo");
		QCOMPARE(speed->getCustomMeterModel().getNumerator(), 3);
		QCOMPARE(speed->getCustomMeterModel().getDenominator(), 16);
		ok("undo");
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::WholeNote);
		QCOMPARE(speed->value(), 2.f);
		ok("undo");
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::QuarterNote);
		ok("undo");
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::None);
		QCOMPARE(speed->value(), 2.f);
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setParamSyncNoChangeTakesNoCheckpoint()
	{
		wobbleKnob("Oscillator speed");
		ok("set_param", {{"knob", WobbleSpeed}, {"sync", 0.75}});
		Engine::projectJournal()->clearJournal();
		ok("set_param", {{"knob", WobbleSpeed}, {"sync", 0.75}});
		QVERIFY(!Engine::projectJournal()->canUndo());
		ok("set_param", {{"knob", WobbleSpeed}, {"sync", QJsonValue::Null}});
		Engine::projectJournal()->clearJournal();
		ok("set_param", {{"knob", WobbleSpeed}, {"sync", QJsonValue::Null}});
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setParamSyncErrorsChangeNothing()
	{
		addInstrumentTrack("Bass");
		wobbleKnob("Oscillator speed");
		Engine::getSong()->setTempo(120);
		const auto arpTime = QString("tracks/\"Bass\"/knobs/\"Arpeggio\"/\"Arpeggio time\"");
		Engine::projectJournal()->clearJournal();
		const auto reason = [&](const QJsonObject& params) {
			const auto error = fail("set_param", params);
			[&] { QCOMPARE(error.code, int{ControlError::InvalidParams}); }();
			return error.data["reason"].toString();
		};

		QCOMPARE(reason({{"knob", "tracks/\"Bass\"/knobs/\"Volume\""}, {"sync", 1}}), QString("not_tempo_sync"));
		QCOMPARE(reason({{"knob", arpTime}, {"sync", 0.01}}), QString("not_a_note_length"));
		QCOMPARE(reason({{"knob", arpTime}, {"sync", 31.5}}), QString("not_a_note_length"));
		QCOMPARE(reason({{"knob", arpTime}, {"sync", 33}}), QString("not_a_note_length"));
		QCOMPARE(reason({{"knob", arpTime}, {"sync", 0}}), QString("not_a_note_length"));
		QCOMPARE(reason({{"knob", arpTime}, {"sync", "1/4"}}), QString("bad_value"));
		QCOMPARE(reason({{"knob", arpTime}, {"sync", 1}, {"value", 200}}), QString("conflicting_params"));
		QCOMPARE(reason({{"knob", arpTime}}), QString("no_params"));

		// The arpeggio time is 25 to 2000 ms, and 1 beat is 500 ms at 120 BPM
		const auto error = fail("set_param", {{"knob", arpTime}, {"sync", 8}});
		QCOMPARE(error.data["reason"].toString(), QString("out_of_range"));
		QCOMPARE(error.data["param"].toString(), QString("sync"));
		QCOMPARE(error.data["min_beats"].toDouble(), 0.05);
		QCOMPARE(error.data["max_beats"].toDouble(), 4.0);
		ok("set_param", {{"knob", arpTime}, {"sync", 4}});
		Engine::projectJournal()->clearJournal();

		// A linked knob keeps its sync, and a new sync is an error
		ok("set_controller_targets", {{"controller", "controllers/\"Wobble\""}, {"add", QJsonArray{arpTime}}});
		Engine::projectJournal()->clearJournal();
		QCOMPARE(reason({{"knob", arpTime}, {"sync", 1}}), QString("controlled"));
		QCOMPARE(reason({{"knob", arpTime}, {"sync", QJsonValue::Null}}), QString("controlled"));
		const auto knob = listedKnob(arpTime);
		QVERIFY(knob["controlled"].toBool());
		QCOMPARE(knob["sync"].toDouble(), 4.0);
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setParamValueStopsSync()
	{
		auto* speed = dynamic_cast<TempoSyncKnobModel*>(wobbleKnob("Oscillator speed"));
		Engine::getSong()->setTempo(120);
		ok("set_param", {{"knob", WobbleSpeed}, {"sync", 0.75}});
		Engine::projectJournal()->clearJournal();

		// The value of 0.75 beat at 120 BPM is 0.375 s. The same value stops sync too.
		const auto knob = ok("set_param", {{"knob", WobbleSpeed}, {"value", 0.375}});
		QVERIFY(knob["sync"].isNull());
		QCOMPARE(knob["sync_stopped"].toDouble(), 0.75);
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::None);
		QVERIFY(!listedKnob(WobbleSpeed).contains("sync_stopped"));

		// One undo step brings back the value and the sync
		ok("set_param", {{"knob", WobbleSpeed}, {"sync", 2}});
		Engine::projectJournal()->clearJournal();
		ok("set_param", {{"knob", WobbleSpeed}, {"value", 3}});
		QCOMPARE(speed->value(), 3.f);
		ok("undo");
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::HalfNote);
		QCOMPARE(speed->value(), 1.f);
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setParamSyncResetsTheRackLfoMultiplier()
	{
		auto* speed = dynamic_cast<TempoSyncKnobModel*>(wobbleKnob("Oscillator speed"));
		auto* multiplier = wobbleKnob("Frequency Multiplier");
		Engine::getSong()->setTempo(120);
		ok("set_param", {{"knob", WobbleMultiplier}, {"value", 2}});
		Engine::projectJournal()->clearJournal();

		auto knob = ok("set_param", {{"knob", WobbleSpeed}, {"sync", 1}});
		QCOMPARE(knob["multiplier_reset"].toBool(), true);
		QVERIFY(!knob.contains("sync_off_beat"));
		QCOMPARE(multiplier->value<int>(), 0);
		knob = ok("set_param", {{"knob", WobbleSpeed}, {"sync", 2}});
		QVERIFY(!knob.contains("multiplier_reset"));

		// A later multiplier change keeps sync, and the knob is off the beat
		ok("set_param", {{"knob", WobbleMultiplier}, {"value", 1}});
		knob = listedKnob(WobbleSpeed);
		QCOMPARE(knob["sync"].toDouble(), 2.0);
		QCOMPARE(knob["sync_off_beat"].toString(), QString("multiplier"));

		// One undo step for each edit, and the first brings back the multiplier with no sync
		ok("undo");
		ok("undo");
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::QuarterNote);
		ok("undo");
		QCOMPARE(speed->syncMode(), TempoSyncKnobModel::SyncMode::None);
		QCOMPARE(multiplier->value<int>(), 2);
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void setParamSyncResetsTheInstrumentLfoMultiplier()
	{
		auto* track = addInstrumentTrack("Bass");
		if (!hasTripleOscillator(track)) { QSKIP("TripleOscillator cannot load in this test executable"); }
		Engine::getSong()->setTempo(120);
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Envelopes/LFOs\"/\"Volume\"/");
		const auto speed = volume + "\"LFO frequency\"";
		const auto x100 = volume + "\"LFO frequency x 100\"";
		ok("set_param", {{"knob", x100}, {"value", true}});
		Engine::projectJournal()->clearJournal();

		// The LFO period is 20 s x value, so 1 beat at 120 BPM is 0.025
		auto knob = ok("set_param", {{"knob", speed}, {"sync", 1}});
		QCOMPARE(knob["multiplier_reset"].toBool(), true);
		QCOMPARE(knob["value"].toDouble(), 0.025);
		QCOMPARE(knob["time_ms"].toDouble(), 500.0);
		QCOMPARE(listedKnob(x100)["value"].toBool(), false);

		ok("set_param", {{"knob", x100}, {"value", true}});
		QCOMPARE(listedKnob(speed)["sync_off_beat"].toString(), QString("multiplier"));
		ok("undo");
		ok("undo");
		QCOMPARE(listedKnob(x100)["value"].toBool(), true);
		QVERIFY(listedKnob(speed)["sync"].isNull());
		QVERIFY(!Engine::projectJournal()->canUndo());
	}

	void syncedKnobThatATempoClampsIsOffTheBeat()
	{
		addInstrumentTrack("Bass");
		const auto arpTime = QString("tracks/\"Bass\"/knobs/\"Arpeggio\"/\"Arpeggio time\"");
		Engine::getSong()->setTempo(120);
		ok("set_param", {{"knob", arpTime}, {"sync", 4}});
		QVERIFY(!listedKnob(arpTime).contains("sync_off_beat"));

		// 4 beats at 60 BPM is 4000 ms, but the knob stops at 2000 ms
		Engine::getSong()->setTempo(60);
		const auto knob = listedKnob(arpTime);
		QCOMPARE(knob["sync"].toDouble(), 4.0);
		QCOMPARE(knob["value"].toDouble(), 2000.0);
		QCOMPARE(knob["sync_off_beat"].toString(), QString("clamped"));
		Engine::getSong()->setTempo(120);
	}

	void setTempoGivesTheSyncedKnobsOffTheBeat()
	{
		addInstrumentTrack("Bass");
		wobbleKnob("Oscillator speed");
		const auto arpTime = QString("tracks/\"Bass\"/knobs/\"Arpeggio\"/\"Arpeggio time\"");
		ok("set_tempo", {{"bpm", 120}});
		ok("set_param", {{"knob", arpTime}, {"sync", 4}});
		ok("set_param", {{"knob", WobbleSpeed}, {"sync", 1}});

		// 4 beats at 60 BPM is more than the 2000 ms of the arpeggio time
		auto result = ok("set_tempo", {{"bpm", 60}});
		QCOMPARE(result["off_beat_syncs"].toArray(), (QJsonArray{arpTime}));
		QCOMPARE(listedKnob(WobbleSpeed)["value"].toDouble(), 1.0);
		result = ok("set_tempo", {{"bpm", 140}});
		QCOMPARE(result["off_beat_syncs"].toArray(), QJsonArray{});

		// An undo of the tempo calculates the synced values again
		ok("undo");
		QCOMPARE(listedKnob(arpTime)["value"].toDouble(), 2000.0);
		QCOMPARE(listedKnob(WobbleSpeed)["value"].toDouble(), 1.0);
		ok("set_tempo", {{"bpm", 120}});
	}

	void everyTempoSyncKnobOfAnEffectCanSync()
	{
		if (!hasEffects()) { QSKIP("The effects cannot load in this test executable"); }
		addInstrumentTrack("Bass");
		Engine::getSong()->setTempo(120);
		const auto effect = addEffect("tracks/\"Bass\"", "delay");
		const auto knobs = allKnobs(effect["path"].toString());
		auto synced = QStringList{};
		for (const auto& item : knobs)
		{
			const auto knob = item.toObject();
			if (knob.contains("sync")) { synced << knob["name"].toString(); }
		}
		QCOMPARE(synced, (QStringList{"Delay samples", "LFO frequency", "LFO amount"}));

		const auto amount = effect["path"].toString() + "/knobs/\"LFO amount\"";
		QVERIFY(listedKnob(amount)["description"].toString().contains("Sync sets the depth to a note length."));
		const auto knob = ok("set_param", {{"knob", amount}, {"sync", 0.0625}});
		QCOMPARE(knob["sync"].toDouble(), 0.0625);
		QCOMPARE(knob["value"].toDouble(), 0.0078125);
	}

	//! add_controller with kind "macro" adds a Macro with one "Value" knob. The
	//! rack lists the LFOs and the Macros in rack order, each with its kind.
	void addMacroController()
	{
		const auto lfo = ok("add_controller", {{"name", "Wobble"}});
		QCOMPARE(lfo["kind"].toString(), QString("lfo"));
		const auto macro = ok("add_controller", {{"name", "Filter"}, {"kind", "macro"}});
		QCOMPARE(macro["kind"].toString(), QString("macro"));
		QCOMPARE(macro["name"].toString(), QString("Filter"));
		QCOMPARE(macro["path"].toString(), QString("controllers/\"Filter\""));
		QCOMPARE(macro["index"].toInt(), 1);
		QVERIFY(macro["handle"].toString().contains(":controller:"));
		QCOMPARE(macro["knobs"].toObject(), (QJsonObject{{"Value", 0.0}}));
		QCOMPARE(macro["targets"].toArray(), QJsonArray{});
		QVERIFY(macro["midi"].isNull());

		const auto& controllers = Engine::getSong()->controllers();
		QCOMPARE(controllers.size(), std::size_t{2});
		QCOMPARE(controllers[1]->type(), Controller::ControllerType::Macro);
		QCOMPARE(controllers[1]->name(), QString("Filter"));
		QVERIFY(!Engine::projectJournal()->canUndo());

		QCOMPARE(ok("list_controllers")["controllers"].toArray(), (QJsonArray{lfo, macro}));
		QCOMPARE(ok("list_controllers", {{"controller", "controllers/1"}})["controllers"].toArray(), QJsonArray{macro});
		QCOMPARE(ok("get_project_summary")["controllers"].toArray(), (QJsonArray{
			QJsonObject{{"handle", lfo["handle"]}, {"path", lfo["path"]}, {"name", "Wobble"}, {"kind", "lfo"}},
			QJsonObject{{"handle", macro["handle"]}, {"path", macro["path"]}, {"name", "Filter"}, {"kind", "macro"}}}));
	}

	//! add_controller checks the kind and the knobs of the kind, and adds nothing on an error
	void addMacroControllerErrorsAndKnobs()
	{
		auto error = fail("add_controller", {{"name", "X"}, {"kind", "xy"}});
		QCOMPARE(reason(error), QString("unknown_kind"));
		QCOMPARE(error.data["param"].toString(), QString("kind"));
		QCOMPARE(error.data["kinds"].toArray(), (QJsonArray{"lfo", "macro"}));
		error = fail("add_controller", {{"name", "X"}, {"kind", "macro"}, {"knobs", QJsonObject{{"Base value", 0.5}}}});
		QCOMPARE(reason(error), QString("unknown_knob"));
		QCOMPARE(error.data["names"].toArray(), QJsonArray{"Value"});
		error = fail("add_controller", {{"name", "X"}, {"kind", "macro"}, {"knobs", QJsonObject{{"Value", 2}}}});
		QCOMPARE(reason(error), QString("out_of_range"));
		error = fail("add_controller", {{"name", "X"}, {"knobs", QJsonObject{{"Value", 0.5}}}});
		QCOMPARE(reason(error), QString("unknown_knob"));
		QCOMPARE(Engine::getSong()->controllers().size(), std::size_t{0});

		const auto macro = ok("add_controller", {{"name", "Filter"}, {"kind", "macro"},
			{"knobs", QJsonObject{{"Value", 0.25}}}});
		QCOMPARE(macro["knobs"].toObject(), (QJsonObject{{"Value", 0.25}}));
		const auto value = QString("controllers/\"Filter\"/knobs/\"Value\"");
		const auto knob = ok("list_params", {{"target", value}})["knobs"].toArray()[0].toObject();
		QCOMPARE(knob["value"].toDouble(), 0.25);
		QCOMPARE(knob["min"].toDouble(), 0.0);
		QCOMPARE(knob["max"].toDouble(), 1.0);
		QVERIFY(knob["description"].toString().contains("Macro"));

		const auto renamed = ok("rename_controller", {{"controller", macro["handle"]}, {"name", "Cutoff"}});
		QCOMPARE(renamed["kind"].toString(), QString("macro"));
		QCOMPARE(renamed["old_name"].toString(), QString("Filter"));
		QCOMPARE(renamed["path"].toString(), QString("controllers/\"Cutoff\""));
	}

	//! The targets of a Macro follow "Value" over their link ranges. A change of
	//! "Value" gets to the targets as a ramp over one period.
	void macroTargetsFollowValue()
	{
		auto* bass = addInstrumentTrack("Bass");
		const auto macro = ok("add_controller", {{"name", "Filter"}, {"kind", "macro"},
			{"knobs", QJsonObject{{"Value", 0.5}}}});
		const auto volume = QString("tracks/\"Bass\"/knobs/\"Volume\"");
		const auto panning = QString("tracks/\"Bass\"/knobs/\"Panning\"");
		const auto value = QString("controllers/\"Filter\"/knobs/\"Value\"");
		Engine::projectJournal()->clearJournal();

		const auto result = ok("set_controller_targets", {{"controller", macro["path"]}, {"add", QJsonArray{
			QJsonObject{{"knob", volume}, {"min", 40}, {"max", 120}}, panning}}});
		QCOMPARE(result["linked"].toInt(), 2);
		QCOMPARE(result["controller"].toObject(), (QJsonObject{{"handle", macro["handle"]}, {"path", macro["path"]}}));
		QVERIFY(!Engine::projectJournal()->canUndo());
		// 40 + (120 - 40) * 0.5
		QCOMPARE(steadyValue(bass->volumeModel()), 80.f);
		QCOMPARE(steadyValue(bass->panningModel()), 0.f);
		QCOMPARE(knobController(volume), (QJsonObject{{"kind", "macro"}, {"name", "Filter"},
			{"handle", macro["handle"]}, {"path", macro["path"]}}));
		QCOMPARE(lfoTargets(macro["path"].toString()), (QStringList{panning, volume}));

		// set_param on "Value" is one undo step and moves the targets
		ok("set_param", {{"knob", value}, {"value", 1}});
		QVERIFY(Engine::projectJournal()->canUndo());
		const auto ramp = bufferValues(bass->volumeModel());
		QVERIFY(ramp.size() > 2);
		QVERIFY(ramp.front() < 82.f);
		// The ramp stops one step before the end value, as for a MIDI link
		QVERIFY(ramp.back() > 119.f && ramp.back() < 120.f);
		QVERIFY(std::is_sorted(ramp.begin(), ramp.end()));
		QCOMPARE(steadyValue(bass->volumeModel()), 120.f);
		QCOMPARE(steadyValue(bass->panningModel()), 100.f);
		for (const auto v : bufferValues(bass->volumeModel())) { QCOMPARE(v, 120.f); }

		// A controlled knob refuses set_param and names the Macro
		const auto error = fail("set_param", {{"knob", volume}, {"value", 10}});
		QCOMPARE(reason(error), QString("controlled"));
		QCOMPARE(error.data["controller"].toObject()["kind"].toString(), QString("macro"));

		// The removal of the Macro cuts the links
		const auto removed = ok("remove_controller", {{"controller", macro["path"]}});
		QCOMPARE(removed["targets"].toArray().size(), 2);
		QVERIFY(!bass->volumeModel()->controllerConnection());
	}

	//! set_midi_controller on the "Value" of a Macro sets the MIDI input of the
	//! Macro and makes no link. A control change sets "Value" with no undo step.
	void macroMidiInputSetsValue()
	{
		useFakeMidi();
		addMidiTrack("Bass");
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto macro = ok("add_controller", {{"name", "Filter"}, {"kind", "macro"}});
		const auto value = QString("controllers/\"Filter\"/knobs/\"Value\"");
		ok("set_controller_targets", {{"controller", macro["path"]}, {"add", QJsonArray{
			QJsonObject{{"knob", "tracks/\"Bass\"/knobs/\"Volume\""}, {"min", 0}, {"max", 100}}}}});
		auto* macroController = dynamic_cast<MacroController*>(Engine::getSong()->controllers()[0]);
		QVERIFY(macroController);
		Engine::projectJournal()->clearJournal();

		auto error = fail("set_midi_controller", {{"knob", value}, {"cc", 48}, {"min", 0.2}});
		QCOMPARE(reason(error), QString("no_range_on_macro_input"));
		QCOMPARE(error.data["param"].toString(), QString("min"));
		QCOMPARE(reason(fail("set_midi_controller", {{"knob", value}, {"cc", 48}, {"max", 1}})),
			QString("no_range_on_macro_input"));

		auto result = ok("set_midi_controller", {{"knob", value}, {"cc", 48}, {"channel", 1}, {"device", apc}});
		QCOMPARE(result["via"].toString(), QString("macro_input"));
		QCOMPARE(result["knob"].toObject()["path"].toString(), value);
		QCOMPARE(result["controller"].toObject()["kind"].toString(), QString("macro"));
		QCOMPARE(result["controller"].toObject()["path"], macro["path"]);
		const auto midi = QJsonObject{{"cc", 48}, {"channel", 1}, {"inputs", QJsonArray{apc}}, {"missing", QJsonArray{}}};
		QCOMPARE(result["midi"].toObject(), midi);
		QVERIFY(result["replaced"].isNull());
		QCOMPARE(ok("list_controllers")["controllers"].toArray()[0].toObject()["midi"].toObject(), midi);
		// No link on "Value", and set_param still works
		QVERIFY(!macroController->valueModel().controllerConnection());
		QVERIFY(knobController(value).isEmpty());

		sendCc(apc, 1, 48, 127);
		QCOMPARE(macroController->valueModel().value(), 1.f);
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);
		// Another CC and another channel do nothing
		sendCc(apc, 1, 49, 0);
		sendCc(apc, 2, 48, 0);
		QCOMPARE(macroController->valueModel().value(), 1.f);
		sendCc(apc, 1, 48, 0);
		QCOMPARE(steadyValue(bass->volumeModel()), 0.f);
		QVERIFY(!Engine::projectJournal()->canUndo());

		// set_param arms the pickup: a CC must pass the value first
		ok("set_param", {{"knob", value}, {"value", 0.5}});
		QCOMPARE(steadyValue(bass->volumeModel()), 50.f);
		sendCc(apc, 1, 48, 10);
		QCOMPARE(steadyValue(bass->volumeModel()), 50.f);
		sendCc(apc, 1, 48, 127);
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);

		// A new CC replaces the input, and a null CC removes it
		result = ok("set_midi_controller", {{"knob", value}, {"cc", 50}});
		QCOMPARE(result["replaced"].toObject(), midi);
		QCOMPARE(result["midi"].toObject()["cc"].toInt(), 50);
		QCOMPARE(result["midi"].toObject()["channel"].toInt(), 0);
		error = fail("set_midi_controller", {{"knob", value}, {"cc", QJsonValue::Null}, {"min", 0}});
		QCOMPARE(reason(error), QString("no_range_on_macro_input"));
		result = ok("set_midi_controller", {{"knob", value}, {"cc", QJsonValue::Null}});
		QCOMPARE(result["via"].toString(), QString("macro_input"));
		QVERIFY(result["midi"].isNull());
		QCOMPARE(result["replaced"].toObject()["cc"].toInt(), 50);
		QVERIFY(ok("list_controllers")["controllers"].toArray()[0].toObject()["midi"].isNull());
		sendCc(apc, 1, 50, 0);
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);
	}

	//! A Macro "Filter" with the MIDI input CC 48 on channel 1 of the APC. The
	//! value and the knob are at the CC @p cc, and the pickup is released.
	MacroController* macroOnApc(int cc)
	{
		useFakeMidi();
		ok("add_controller", {{"name", "Filter"}, {"kind", "macro"}});
		ok("set_midi_controller", {{"knob", "controllers/\"Filter\"/knobs/\"Value\""}, {"cc", 48}, {"channel", 1},
			{"device", "APC Key 25:APC Key 25"}});
		auto* macro = dynamic_cast<MacroController*>(Engine::getSong()->controllers()[0]);
		[&] { QVERIFY(macro); }();
		sendCc("APC Key 25:APC Key 25", 1, 48, cc);
		[&] { QCOMPARE(macro->valueModel().value(), cc / 127.f); }();
		return macro;
	}

	//! Does what Song::processAutomations does while a clip gives @p value to @p knob
	static void holdByClip(AutomatableModel& knob, float value)
	{
		knob.setUseControllerValue(false);
		knob.setValue(value, true);
	}

	//! While an automation clip holds the "Value" of a Macro, a CC does not write
	//! it, not even for one period
	void macroIgnoresMidiWhileClipHolds()
	{
		auto* macro = macroOnApc(64);
		auto& value = macro->valueModel();
		holdByClip(value, 0.3f);
		QVERIFY(!value.useControllerValue());
		for (const auto cc : {127, 0, 38, 64})
		{
			sendCc("APC Key 25:APC Key 25", 1, 48, cc);
			QCOMPARE(value.value(), 0.3f);
		}
	}

	//! After a clip ends, the Macro keeps the clip value. A CC on one side of the
	//! value does not write. A CC that passes the value writes it and releases
	//! the pickup.
	void macroPicksUpAfterClipEnds()
	{
		const auto apc = QString("APC Key 25:APC Key 25");
		auto* macro = macroOnApc(127);
		auto& value = macro->valueModel();
		holdByClip(value, 0.3f);
		value.setUseControllerValue(true);

		sendCc(apc, 1, 48, 100);
		QCOMPARE(value.value(), 0.3f);
		sendCc(apc, 1, 48, 60);
		QCOMPARE(value.value(), 0.3f);
		// 20 is on the other side of 0.3 (38.1)
		sendCc(apc, 1, 48, 20);
		QCOMPARE(value.value(), 20 / 127.f);
		// Released: each CC writes
		sendCc(apc, 1, 48, 90);
		QCOMPARE(value.value(), 90 / 127.f);
	}

	//! A CC that lands on the value within one CC step releases the pickup
	void macroPicksUpOnTheValue()
	{
		const auto apc = QString("APC Key 25:APC Key 25");
		auto* macro = macroOnApc(127);
		auto& value = macro->valueModel();
		ok("set_param", {{"knob", "controllers/\"Filter\"/knobs/\"Value\""}, {"value", 0.5}});
		sendCc(apc, 1, 48, 66);
		QCOMPARE(value.value(), 0.5f);
		sendCc(apc, 1, 48, 64);
		QCOMPARE(value.value(), 64 / 127.f);
		sendCc(apc, 1, 48, 66);
		QCOMPARE(value.value(), 66 / 127.f);
	}

	//! A CC while a clip holds the value arms the pickup, also when the clip
	//! value is the same as the value before
	void macroCcWhileHeldArmsPickup()
	{
		const auto apc = QString("APC Key 25:APC Key 25");
		auto* macro = macroOnApc(64);
		auto& value = macro->valueModel();
		holdByClip(value, 64 / 127.f);
		sendCc(apc, 1, 48, 127);
		value.setUseControllerValue(true);
		sendCc(apc, 1, 48, 120);
		QCOMPARE(value.value(), 64 / 127.f);
	}

	//! Each write that does not come from the MIDI input of the Macro arms the
	//! pickup: set_param, a GUI knob move and undo
	void macroWritesArmPickup()
	{
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto knob = QString("controllers/\"Filter\"/knobs/\"Value\"");
		auto* macro = macroOnApc(127);
		auto& value = macro->valueModel();

		ok("set_param", {{"knob", knob}, {"value", 0.5}});
		sendCc(apc, 1, 48, 127);
		QCOMPARE(value.value(), 0.5f);
		sendCc(apc, 1, 48, 0);
		QCOMPARE(value.value(), 0.f);

		// A GUI knob move
		value.setValue(0.25f);
		sendCc(apc, 1, 48, 10);
		QCOMPARE(value.value(), 0.25f);
		sendCc(apc, 1, 48, 50);
		QCOMPARE(value.value(), 50 / 127.f);

		// Undo of the GUI move gives 0 again
		ok("undo");
		QCOMPARE(value.value(), 0.f);
		sendCc(apc, 1, 48, 50);
		QCOMPARE(value.value(), 0.f);
	}

	//! A Macro has its pickup armed after a load
	void macroPickupArmedAfterLoad()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("macro.mmp");
		saveMacroSong(file);
		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(file);
		auto* macro = dynamic_cast<MacroController*>(Engine::getSong()->controllers()[0]);
		QVERIFY(macro);
		sendCc("APC Key 25:APC Key 25", 1, 48, 0);
		QCOMPARE(macro->valueModel().value(), 0.75f);
		sendCc("APC Key 25:APC Key 25", 1, 48, 127);
		QCOMPARE(macro->valueModel().value(), 1.f);
	}

	//! A Macro "Filter" at 0.75 that controls the "Bass" volume from 40 to 120,
	//! with the MIDI input CC 48 on channel 1 of the APC, saved to @p file
	void saveMacroSong(const QString& file)
	{
		useFakeMidi();
		newProjectWithNoFile();
		addMidiTrack("Bass");
		const auto apc = QString("APC Key 25:APC Key 25");
		ok("add_controller", {{"name", "Filter"}, {"kind", "macro"}, {"knobs", QJsonObject{{"Value", 0.75}}}});
		ok("set_controller_targets", {{"controller", "controllers/\"Filter\""}, {"add", QJsonArray{
			QJsonObject{{"knob", "tracks/\"Bass\"/knobs/\"Volume\""}, {"min", 40}, {"max", 120}}}}});
		ok("set_midi_controller", {{"knob", "controllers/\"Filter\"/knobs/\"Value\""}, {"cc", 48}, {"channel", 1},
			{"device", apc}});
		ok("save_project", {{"path", file}});
	}

	//! The one controller element in the <controllers> section of a saved song
	static QDomElement savedController(QDomDocument& doc, const QString& file)
	{
		QFile in(file);
		[&] { QVERIFY(in.open(QIODevice::ReadOnly)); }();
		[&] { QVERIFY(bool(doc.setContent(&in))); }();
		const auto controllers = doc.elementsByTagName("controllers").at(0).toElement();
		[&] { QCOMPARE(controllers.childNodes().size(), 1); }();
		return controllers.firstChildElement();
	}

	//! A Macro saves as a constant LFO with the marker macro="1" and loads again
	//! as a Macro with its value, its links, their ranges and its MIDI input
	void macroStaysAfterSaveAndLoad()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("macro.mmp");
		saveMacroSong(file);
		const auto apc = QString("APC Key 25:APC Key 25");

		auto doc = QDomDocument{};
		const auto element = savedController(doc, file);
		QCOMPARE(element.tagName(), QString("lfocontroller"));
		QCOMPARE(element.attribute("type"), QString("1"));
		QCOMPARE(element.attribute("macro"), QString("1"));
		QCOMPARE(element.attribute("name"), QString("Filter"));
		QCOMPARE(element.attribute("base").toFloat(), 0.75f);
		QCOMPARE(element.attribute("amount").toFloat(), 0.f);
		QCOMPARE(element.attribute("midi_cc"), QString("48"));
		QCOMPARE(element.attribute("midi_channel"), QString("1"));
		QCOMPARE(element.attribute("midi_inputs"), apc);

		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(file);
		QCOMPARE(Engine::getSong()->controllers().size(), std::size_t{1});
		QCOMPARE(Engine::getSong()->controllers()[0]->type(), Controller::ControllerType::Macro);
		const auto entry = ok("list_controllers")["controllers"].toArray()[0].toObject();
		QCOMPARE(entry["kind"].toString(), QString("macro"));
		QCOMPARE(entry["name"].toString(), QString("Filter"));
		QCOMPARE(entry["knobs"].toObject(), (QJsonObject{{"Value", 0.75}}));
		QCOMPARE(entry["midi"].toObject(), (QJsonObject{{"cc", 48}, {"channel", 1}, {"inputs", QJsonArray{apc}},
			{"missing", QJsonArray{}}}));
		QCOMPARE(entry["targets"].toArray().size(), 1);
		QCOMPARE(entry["targets"].toArray()[0].toObject()["min"].toInt(), 40);
		QCOMPARE(entry["targets"].toArray()[0].toObject()["max"].toInt(), 120);
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);
		// After a load the pickup is armed: the knob must pass the value 0.75 first
		sendCc(apc, 1, 48, 127);
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);
		sendCc(apc, 1, 48, 0);
		QCOMPARE(steadyValue(bass->volumeModel()), 40.f);
	}

	//! Old builds and upstream LMMS do not know the marker. With no marker the
	//! saved form loads as a constant LFO that holds the knobs at the Macro value.
	void savedMacroLoadsAsPlainLfo()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("macro.mmp");
		saveMacroSong(file);
		auto doc = QDomDocument{};
		auto element = savedController(doc, file);
		element.removeAttribute("macro");
		const auto oldFile = dir.filePath("old.mmp");
		{
			QFile out(oldFile);
			QVERIFY(out.open(QIODevice::WriteOnly));
			out.write(doc.toByteArray());
		}

		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(oldFile);
		QCOMPARE(Engine::getSong()->controllers().size(), std::size_t{1});
		QCOMPARE(Engine::getSong()->controllers()[0]->type(), Controller::ControllerType::Lfo);
		const auto entry = ok("list_controllers")["controllers"].toArray()[0].toObject();
		QCOMPARE(entry["kind"].toString(), QString("lfo"));
		QCOMPARE(entry["name"].toString(), QString("Filter"));
		QCOMPARE(entry["knobs"].toObject()["Base value"].toDouble(), 0.75);
		QCOMPARE(entry["knobs"].toObject()["Oscillator amount"].toDouble(), 0.0);
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		QCOMPARE(steadyValue(bass->volumeModel()), 100.f);
	}

	//! The saved "midi_inputs" of the one controller of a saved song
	QString savedMacroInputs(const QString& file)
	{
		ok("save_project", {{"path", file}});
		auto doc = QDomDocument{};
		return savedController(doc, file).attribute("midi_inputs");
	}

	//! The "midi" object of the first rack controller in list_controllers
	QJsonObject listedMacroMidi()
	{
		return ok("list_controllers")["controllers"].toArray()[0].toObject()["midi"].toObject();
	}

	//! A Macro keeps a saved device that is not connected at load. It shows the
	//! device in "missing", saves it again, and connects it when it comes.
	void macroKeepsMissingDevice()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("macro.mmp");
		saveMacroSong(file);
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto iac = QString("IAC Driver:Bus 1");

		m_midi->setInputs({iac, "Synth, Port 1"});
		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(file);
		QCOMPARE(listedMacroMidi(), (QJsonObject{{"cc", 48}, {"channel", 1}, {"inputs", QJsonArray{}},
			{"missing", QJsonArray{apc}}}));
		const auto again = dir.filePath("again.mmp");
		QCOMPARE(savedMacroInputs(again), apc);

		// The device comes back: the Macro connects it
		m_midi->setInputs({apc, iac});
		QCOMPARE(listedMacroMidi(), (QJsonObject{{"cc", 48}, {"channel", 1}, {"inputs", QJsonArray{apc}},
			{"missing", QJsonArray{}}}));
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		// The pickup is armed after the load: the knob passes 0.75 first
		sendCc(apc, 1, 48, 127);
		sendCc(apc, 1, 48, 0);
		QCOMPARE(steadyValue(bass->volumeModel()), 40.f);
		QCOMPARE(savedMacroInputs(again), apc);
	}

	//! A connected device of a Macro that leaves the device list is kept as missing
	void macroKeepsDeviceThatLeaves()
	{
		QTemporaryDir dir;
		saveMacroSong(dir.filePath("macro.mmp"));
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto iac = QString("IAC Driver:Bus 1");
		const auto value = QString("controllers/\"Filter\"/knobs/\"Value\"");
		ok("set_midi_controller", {{"knob", value}, {"cc", 48}, {"channel", 1}});
		QCOMPARE(listedMacroMidi()["inputs"].toArray(), (QJsonArray{apc, iac, "Synth, Port 1"}));

		m_midi->setInputs({iac});
		QCOMPARE(listedMacroMidi()["inputs"].toArray(), QJsonArray{iac});
		QCOMPARE(listedMacroMidi()["missing"].toArray(), (QJsonArray{apc, "Synth", " Port 1"}));
		const auto file = dir.filePath("again.mmp");
		QCOMPARE(savedMacroInputs(file), QString("%1,%2,Synth, Port 1").arg(apc, iac));

		// The kept names load again in their saved order, with the connected one too
		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(file);
		QCOMPARE(listedMacroMidi()["inputs"].toArray(), QJsonArray{iac});
		QCOMPARE(listedMacroMidi()["missing"].toArray(), (QJsonArray{apc, "Synth", " Port 1"}));
		m_midi->setInputs({iac, "Synth, Port 1"});
		QCOMPARE(listedMacroMidi()["inputs"].toArray(), (QJsonArray{iac, "Synth, Port 1"}));
		QCOMPARE(listedMacroMidi()["missing"].toArray(), QJsonArray{apc});
	}

	//! set_midi_controller on "Value" replaces the whole input: the kept names go.
	//! "replaced" shows them. A null CC also removes them.
	void macroInputDropsMissingDevices()
	{
		QTemporaryDir dir;
		const auto file = dir.filePath("macro.mmp");
		saveMacroSong(file);
		const auto apc = QString("APC Key 25:APC Key 25");
		const auto iac = QString("IAC Driver:Bus 1");
		const auto value = QString("controllers/\"Filter\"/knobs/\"Value\"");

		m_midi->setInputs({iac});
		Engine::getSong()->createNewProject();
		Engine::getSong()->loadProject(file);
		auto result = ok("set_midi_controller", {{"knob", value}, {"cc", 49}});
		QCOMPARE(result["replaced"].toObject(), (QJsonObject{{"cc", 48}, {"channel", 1}, {"inputs", QJsonArray{}},
			{"missing", QJsonArray{apc}}}));
		QCOMPARE(result["midi"].toObject(), (QJsonObject{{"cc", 49}, {"channel", 0}, {"inputs", QJsonArray{iac}},
			{"missing", QJsonArray{}}}));
		QCOMPARE(savedMacroInputs(dir.filePath("again.mmp")), iac);
		m_midi->setInputs({apc, iac});
		QCOMPARE(listedMacroMidi()["inputs"].toArray(), QJsonArray{iac});

		// A device that is not in the list stays an error
		QCOMPARE(reason(fail("set_midi_controller", {{"knob", value}, {"cc", 49}, {"device", "Gone"}})),
			QString("unknown_midi_device"));

		Engine::getSong()->createNewProject();
		m_midi->setInputs({iac});
		Engine::getSong()->loadProject(file);
		result = ok("set_midi_controller", {{"knob", value}, {"cc", QJsonValue::Null}});
		QCOMPARE(result["replaced"].toObject()["missing"].toArray(), QJsonArray{apc});
		QVERIFY(result["midi"].isNull());
		m_midi->setInputs({apc, iac});
		QVERIFY(ok("list_controllers")["controllers"].toArray()[0].toObject()["midi"].isNull());
	}

	//! The loop check follows the links of Macros. A Macro can control the knobs
	//! of an LFO, and an LFO can control the "Value" of a Macro.
	void macroLoopsAndLinksOnValue()
	{
		useFakeMidi();
		addMidiTrack("Bass");
		auto* bass = dynamic_cast<InstrumentTrack*>(Engine::getSong()->tracks().front());
		const auto apc = QString("APC Key 25:APC Key 25");
		ok("add_controller", {{"name", "A"}, {"kind", "macro"}});
		ok("add_controller", {{"name", "B"}, {"kind", "macro"}});
		ok("add_controller", {{"name", "Wobble"}});
		const auto a = QString("controllers/\"A\"");
		const auto b = QString("controllers/\"B\"");
		const auto wobble = QString("controllers/\"Wobble\"");
		const auto aValue = a + "/knobs/\"Value\"";
		const auto bValue = b + "/knobs/\"Value\"";

		// A Macro on its own "Value"
		QCOMPARE(reason(fail("set_controller_targets", {{"controller", a}, {"add", QJsonArray{aValue}}})),
			QString("controller_loop"));
		// A -> B and then B -> A
		ok("set_controller_targets", {{"controller", a}, {"add", QJsonArray{bValue}}});
		QCOMPARE(controllerPath(bValue), a);
		QCOMPARE(reason(fail("set_controller_targets", {{"controller", b}, {"add", QJsonArray{aValue}}})),
			QString("controller_loop"));
		// B -> Wobble "Base value", and then Wobble -> A closes the loop A -> B -> Wobble -> A
		ok("set_controller_targets", {{"controller", b}, {"add", QJsonArray{wobble + "/knobs/\"Base value\""}}});
		QCOMPARE(reason(fail("set_controller_targets", {{"controller", wobble}, {"add", QJsonArray{aValue}}})),
			QString("controller_loop"));

		// A Macro can control a knob of an LFO
		ok("set_controller_targets", {{"controller", a}, {"add", QJsonArray{wobble + "/knobs/\"Oscillator speed\""}}});
		QCOMPARE(controllerPath(wobble + "/knobs/\"Oscillator speed\""), a);

		// An LFO on the "Value" of a Macro with no loop. Then set_param on "Value"
		// is refused, and the MIDI input has no effect.
		ok("add_controller", {{"name", "C"}, {"kind", "macro"}});
		ok("add_controller", {{"name", "Drift"}});
		const auto c = QString("controllers/\"C\"");
		const auto cValue = c + "/knobs/\"Value\"";
		ok("set_param", {{"knob", "controllers/\"Drift\"/knobs/\"Oscillator amount\""}, {"value", 0}});
		ok("set_param", {{"knob", "controllers/\"Drift\"/knobs/\"Base value\""}, {"value", 0.25}});
		ok("set_controller_targets", {{"controller", "controllers/\"Drift\""}, {"add", QJsonArray{cValue}}});
		ok("set_controller_targets", {{"controller", c}, {"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Panning\""}}});
		QCOMPARE(reason(fail("set_param", {{"knob", cValue}, {"value", 1}})), QString("controlled"));
		ok("set_midi_controller", {{"knob", cValue}, {"cc", 48}, {"channel", 1}, {"device", apc}});
		sendCc(apc, 1, 48, 127);
		// -100 + 200 * 0.25
		QCOMPARE(steadyValue(bass->panningModel()), -50.f);
	}

	//! A socket undo of an unrelated edit keeps the links of a Macro
	void macroLinksStayAfterSocketUndo()
	{
		auto* bass = addInstrumentTrack("Bass");
		ok("add_controller", {{"name", "Filter"}, {"kind", "macro"}});
		auto* macro = Engine::getSong()->controllers()[0];
		ok("set_controller_targets", {{"controller", "controllers/\"Filter\""}, {"add", QJsonArray{
			QJsonObject{{"knob", "tracks/\"Bass\"/knobs/\"Volume\""}, {"min", 40}, {"max", 120}}}}});
		Engine::projectJournal()->clearJournal();
		ok("rename_track", {{"track", "tracks/\"Bass\""}, {"name", "Bass 2"}});
		ok("undo");
		QCOMPARE(bass->volumeModel()->controllerConnection()->getController(), macro);
		QCOMPARE(macro->connectionCount(), 1);
		QCOMPARE(linkRange("tracks/\"Bass\"/knobs/\"Volume\""), (QJsonObject{{"min", 40}, {"max", 120}}));
	}

	//! An automation clip moves the "Value" of a Macro, and the removal of the
	//! Macro lists the clip
	void macroValueAutomation()
	{
		auto* bass = addInstrumentTrack("Bass");
		ok("add_controller", {{"name", "Filter"}, {"kind", "macro"}});
		const auto value = QString("controllers/\"Filter\"/knobs/\"Value\"");
		ok("set_controller_targets", {{"controller", "controllers/\"Filter\""},
			{"add", QJsonArray{"tracks/\"Bass\"/knobs/\"Volume\""}}});
		auto* clip = addAutomationClip(addAutomationTrack("Auto"), 0);
		ok("set_automation_targets", {{"clip", "tracks/1/clips/0"}, {"add", QJsonArray{value}}});
		QCOMPARE(clip->objects().size(), std::size_t{1});
		const auto removed = ok("remove_controller", {{"controller", "controllers/\"Filter\""}});
		QCOMPARE(removed["automation_to_check"].toArray().size(), 1);
		QVERIFY(clip->objects().empty());
		QVERIFY(!bass->volumeModel()->controllerConnection());
	}

	void methodsListAllFiftyFourMethods()
	{
		const auto methods = ControlApi::methods();
		QCOMPARE(methods.size(), 54);
		for (const auto* name : {"set_tempo", "transport", "set_loop", "undo", "redo", "save_project", "open_project",
			"load_file",
			"find_files", "add_pattern_track", "add_pattern_clip", "list_patterns", "set_steps",
			"add_automation_track", "add_automation_clip", "get_automation", "set_automation",
			"set_automation_targets", "find_effects", "list_effects", "add_effect", "remove_effect", "move_effect",
			"list_mixer_channels", "add_mixer_channel", "rename_mixer_channel", "move_mixer_channel",
			"remove_mixer_channel", "add_send", "remove_send", "set_controller_targets", "list_midi_devices",
			"set_midi_devices", "set_midi_controller", "list_controllers", "add_controller", "rename_controller",
			"remove_controller", "duplicate_clip", "edit_track"})
		{
			QVERIFY2(methods.contains(name), name);
		}
	}
};

QTEST_GUILESS_MAIN(ControlApiTest)
#include "ControlApiTest.moc"
