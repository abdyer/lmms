/*
 * AutomationTrackTest.cpp
 *
 * Copyright (c) 2017 Lukas W <lukaswhl/at/gmail.com>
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
#include <QtTest>


#include "AutomationClip.h"
#include "AutomationTrack.h"
#include "DetuningHelper.h"
#include "InstrumentTrack.h"
#include "MidiClip.h"
#include "PatternClip.h"
#include "PatternTrack.h"
#include "PatternStore.h"

#include "Engine.h"
#include "Song.h"

class AutomationTrackTest : public QObject
{
	Q_OBJECT
private slots:
	void initTestCase()
	{
		using namespace lmms;
		Engine::init(true);
	}

	void cleanupTestCase()
	{
		using namespace lmms;
		Engine::destroy();
	}

	void testClipLinear()
	{
		using namespace lmms;

		AutomationClip c(nullptr);
		c.setProgressionType(AutomationClip::ProgressionType::Linear);
		c.putValue(0, 0.0, false);
		c.putValue(100, 1.0, false);

		QCOMPARE(c.valueAt(0), 0.0f);
		QCOMPARE(c.valueAt(25), 0.25f);
		QCOMPARE(c.valueAt(50), 0.5f);
		QCOMPARE(c.valueAt(75), 0.75f);
		QCOMPARE(c.valueAt(100), 1.0f);
		QCOMPARE(c.valueAt(150), 1.0f);
	}

	void testClipDiscrete()
	{
		using namespace lmms;

		AutomationClip c(nullptr);
		c.setProgressionType(AutomationClip::ProgressionType::Discrete);
		c.putValue(0, 0.0, false);
		c.putValue(100, 1.0, false);

		QCOMPARE(c.valueAt(0), 0.0f);
		QCOMPARE(c.valueAt(50), 0.0f);
		QCOMPARE(c.valueAt(100), 1.0f);
		QCOMPARE(c.valueAt(150), 1.0f);
	}

	void testClips()
	{
		using namespace lmms;

		FloatModel model;

		auto song = Engine::getSong();
		AutomationTrack track(song);

		AutomationClip c1(&track);
		c1.setProgressionType(AutomationClip::ProgressionType::Linear);
		c1.putValue(0, 0.0, false);
		c1.putValue(10, 1.0, false);
		c1.movePosition(0);
		c1.addObject(&model);

		AutomationClip c2(&track);
		c2.setProgressionType(AutomationClip::ProgressionType::Linear);
		c2.putValue(0, 0.0, false);
		c2.putValue(100, 1.0, false);
		c2.movePosition(100);
		c2.addObject(&model);

		AutomationClip c3(&track);
		c3.addObject(&model);
		//XXX: Why is this even necessary?
		c3.clear();

		QCOMPARE(song->automatedValuesAt(  0)[&model], 0.0f);
		QCOMPARE(song->automatedValuesAt(  5)[&model], 0.5f);
		QCOMPARE(song->automatedValuesAt( 10)[&model], 1.0f);
		QCOMPARE(song->automatedValuesAt( 50)[&model], 1.0f);
		QCOMPARE(song->automatedValuesAt(100)[&model], 0.0f);
		QCOMPARE(song->automatedValuesAt(150)[&model], 0.5f);
	}

	void testLengthRespected()
	{
		using namespace lmms;

		FloatModel model;

		auto song = Engine::getSong();
		AutomationTrack track(song);

		AutomationClip c(&track);
		c.setProgressionType(AutomationClip::ProgressionType::Linear);
		c.addObject(&model);

		c.putValue(0, 0.0, false);
		c.putValue(100, 1.0, false);

		c.changeLength(100);
		QCOMPARE(song->automatedValuesAt(  0)[&model], 0.0f);
		QCOMPARE(song->automatedValuesAt( 50)[&model], 0.5f);
		QCOMPARE(song->automatedValuesAt(100)[&model], 1.0f);

		c.changeLength(50);
		QCOMPARE(song->automatedValuesAt(  0)[&model], 0.0f);
		QCOMPARE(song->automatedValuesAt( 50)[&model], 0.5f);
		QCOMPARE(song->automatedValuesAt(100)[&model], 0.5f);
	}

	void testHoldAfterClipEndOff()
	{
		using namespace lmms;

		FloatModel model;

		auto song = Engine::getSong();
		AutomationTrack track(song);
		track.setHoldAfterClipEnd(false);

		// Clip 1 from 0 to 50, clip 2 from 100 to 150, a gap from 50 to 100
		AutomationClip c1(&track);
		c1.setProgressionType(AutomationClip::ProgressionType::Linear);
		c1.putValue(0, 0.0, false);
		c1.putValue(50, 1.0, false);
		c1.setAutoResize(false);
		c1.changeLength(50);
		c1.movePosition(0);
		c1.addObject(&model);

		AutomationClip c2(&track);
		c2.setProgressionType(AutomationClip::ProgressionType::Discrete);
		c2.putValue(0, 0.25, false);
		c2.setAutoResize(false);
		c2.changeLength(50);
		c2.movePosition(100);
		c2.addObject(&model);

		QCOMPARE(song->automatedValuesAt( 0)[&model], 0.0f);
		QCOMPARE(song->automatedValuesAt(25)[&model], 0.5f);
		// The clip end and the gap give no value: the knob goes back to its controller
		QVERIFY(!song->automatedValuesAt( 50).contains(&model));
		QVERIFY(!song->automatedValuesAt( 75).contains(&model));
		// The next clip gives its value again
		QCOMPARE(song->automatedValuesAt(100)[&model], 0.25f);
		QCOMPARE(song->automatedValuesAt(149)[&model], 0.25f);
		// After the last clip: no value
		QVERIFY(!song->automatedValuesAt(150).contains(&model));
		QVERIFY(!song->automatedValuesAt(1000).contains(&model));
	}

	void testHoldAfterClipEndOn()
	{
		using namespace lmms;

		FloatModel model;

		auto song = Engine::getSong();
		AutomationTrack track(song);
		QVERIFY(track.holdAfterClipEnd());

		AutomationClip c1(&track);
		c1.setProgressionType(AutomationClip::ProgressionType::Linear);
		c1.putValue(0, 0.0, false);
		c1.putValue(50, 1.0, false);
		c1.setAutoResize(false);
		c1.changeLength(50);
		c1.movePosition(0);
		c1.addObject(&model);

		// The last value holds after the clip end, as before
		QCOMPARE(song->automatedValuesAt(25)[&model], 0.5f);
		QCOMPARE(song->automatedValuesAt(75)[&model], 1.0f);
		QCOMPARE(song->automatedValuesAt(1000)[&model], 1.0f);
	}

	void testHoldAfterClipEndOffKeepsOtherTracks()
	{
		using namespace lmms;

		FloatModel model;

		auto song = Engine::getSong();
		AutomationTrack holding(song);
		AutomationTrack releasing(song);
		releasing.setHoldAfterClipEnd(false);

		AutomationClip held(&holding);
		held.setProgressionType(AutomationClip::ProgressionType::Discrete);
		held.putValue(0, 0.75, false);
		held.setAutoResize(false);
		held.changeLength(10);
		held.movePosition(0);
		held.addObject(&model);

		AutomationClip released(&releasing);
		released.setProgressionType(AutomationClip::ProgressionType::Discrete);
		released.putValue(0, 0.25, false);
		released.setAutoResize(false);
		released.changeLength(10);
		released.movePosition(20);
		released.addObject(&model);

		// After the released clip ends, the clip on the holding track still holds the knob
		QCOMPARE(song->automatedValuesAt(25)[&model], 0.25f);
		QCOMPARE(song->automatedValuesAt(50)[&model], 0.75f);
	}

	void testHoldAfterClipEndSaveLoad()
	{
		using namespace lmms;

		auto song = Engine::getSong();
		QDomDocument doc;

		AutomationTrack on(song);
		auto onElement = doc.createElement("track");
		on.saveSettings(doc, onElement);
		// No attribute when on, so that old songs and old LMMS builds do not change
		QVERIFY(!onElement.firstChildElement("automationtrack").hasAttribute("hold"));

		AutomationTrack off(song);
		off.setHoldAfterClipEnd(false);
		auto offElement = doc.createElement("track");
		off.saveSettings(doc, offElement);
		QCOMPARE(offElement.firstChildElement("automationtrack").attribute("hold"), QString("0"));

		AutomationTrack loaded(song);
		loaded.loadSettings(offElement);
		QVERIFY(!loaded.holdAfterClipEnd());

		// A track with no attribute is on: undo of a change to off restores on
		loaded.loadSettings(onElement);
		QVERIFY(loaded.holdAfterClipEnd());
	}

	void testInlineAutomation()
	{
		using namespace lmms;

		auto song = Engine::getSong();

		InstrumentTrack instrumentTrack(song);

		MidiClip midiClip(&instrumentTrack);
		midiClip.changeLength(TimePos(4, 0));
		Note* note = midiClip.addNote(Note(TimePos(4, 0)), false);
		note->createDetuning();

		auto clip = note->detuning()->automationClip();
		clip->setProgressionType( AutomationClip::ProgressionType::Linear );
		clip->putValue(TimePos(0, 0), 0.0);
		clip->putValue(TimePos(4, 0), 1.0);

		QCOMPARE(clip->valueAt(TimePos(0, 0)), 0.0f);
		QCOMPARE(clip->valueAt(TimePos(1, 0)), 0.25f);
		QCOMPARE(clip->valueAt(TimePos(2, 0)), 0.5f);
		QCOMPARE(clip->valueAt(TimePos(4, 0)), 1.0f);
	}

	void testPatternTrack()
	{
		using namespace lmms;

		auto song = Engine::getSong();
		auto patternStore = Engine::patternStore();
		PatternTrack patternTrack(song);
		AutomationTrack automationTrack(patternStore);
		automationTrack.createClipsForPattern(patternStore->numOfPatterns() - 1);

		QVERIFY(automationTrack.numOfClips());
		auto c1 = dynamic_cast<AutomationClip*>(automationTrack.getClip(0));
		QVERIFY(c1);

		FloatModel model;

		c1->setProgressionType(AutomationClip::ProgressionType::Linear);
		c1->putValue(0, 0.0, false);
		c1->putValue(10, 1.0, false);
		c1->addObject(&model);

		QCOMPARE(patternStore->automatedValuesAt( 0, patternTrack.patternIndex())[&model], 0.0f);
		QCOMPARE(patternStore->automatedValuesAt( 5, patternTrack.patternIndex())[&model], 0.5f);
		QCOMPARE(patternStore->automatedValuesAt(10, patternTrack.patternIndex())[&model], 1.0f);
		QCOMPARE(patternStore->automatedValuesAt(50, patternTrack.patternIndex())[&model], 1.0f);

		PatternTrack patternTrack2(song);

		QCOMPARE(patternStore->automatedValuesAt(5, patternTrack.patternIndex())[&model], 0.5f);
		QVERIFY(! patternStore->automatedValuesAt(5, patternTrack2.patternIndex()).size());

		PatternClip clip(&patternTrack);
		clip.changeLength(TimePos::ticksPerBar() * 2);
		clip.movePosition(0);

		QCOMPARE(song->automatedValuesAt(0)[&model], 0.0f);
		QCOMPARE(song->automatedValuesAt(5)[&model], 0.5f);
		QCOMPARE(song->automatedValuesAt(TimePos::ticksPerBar() + 5)[&model], 0.5f);
	}

	void testGlobalAutomation()
	{
		using namespace lmms;

		// Global automation should not have priority, see https://github.com/LMMS/lmms/issues/4268
		// Tests regression caused by 75077f6200a5aee3a5821aae48a3b8466ed8714a
		auto song = Engine::getSong();

		auto globalTrack = song->globalAutomationTrack();
		AutomationClip globalClip(globalTrack);

		AutomationTrack localTrack(song);
		AutomationClip localClip(&localTrack);

		FloatModel model;
		globalClip.setProgressionType(AutomationClip::ProgressionType::Discrete);
		localClip.setProgressionType(AutomationClip::ProgressionType::Discrete);
		globalClip.addObject(&model);
		localClip.addObject(&model);
		globalClip.putValue(0, 100.0f, false);
		localClip.putValue(0, 50.0f, false);

		QCOMPARE(song->automatedValuesAt(0)[&model], 50.0f);
	}

};

QTEST_GUILESS_MAIN(AutomationTrackTest)
#include "AutomationTrackTest.moc"
