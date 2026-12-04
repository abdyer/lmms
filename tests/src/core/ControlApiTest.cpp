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

#include <QJsonArray>
#include <QtTest>

#include "AutomatableModel.h"
#include "ControlApi.h"
#include "Instrument.h"
#include "lmmsconfig.h"
#include "Engine.h"
#include "InstrumentTrack.h"
#include "MidiClip.h"
#include "Note.h"
#include "SampleClip.h"
#include "Song.h"

using namespace lmms;

class ControlApiTest : public QObject
{
	Q_OBJECT
private:
	ControlApi* m_api = nullptr;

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

	static QJsonObject findByName(const QJsonArray& list, const QString& name)
	{
		for (const auto& item : list)
		{
			if (item.toObject()["name"].toString() == name) { return item.toObject(); }
		}
		return {};
	}

private slots:
	void initTestCase()
	{
		Engine::init(true);
		m_api = new ControlApi;
	}

	void cleanupTestCase()
	{
		delete m_api;
		Engine::destroy();
	}

	void init()
	{
		Engine::getSong()->clearProject();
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
		QVERIFY(!drums.contains("volume"));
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
		QCOMPARE(matches[1].toObject()["handle"].toString(), QString("%1:knob:%2").arg(m_api->gen()).arg(twin->id()));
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
};

QTEST_GUILESS_MAIN(ControlApiTest)
#include "ControlApiTest.moc"
