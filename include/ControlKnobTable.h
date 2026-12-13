/*
 * ControlKnobTable.h - units, names and notes of knobs for the control socket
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

#ifndef LMMS_CONTROL_KNOB_TABLE_H
#define LMMS_CONTROL_KNOB_TABLE_H

#include <optional>
#include <vector>

#include <QString>
#include <QStringList>

#include "lmms_export.h"

namespace lmms
{

class AutomatableModel;
class Model;

//! How the real time of a knob follows from its value
enum class ControlKnobTime
{
	None,
	Envelope, //!< 5 s x value^2
	EnvelopeDecay, //!< 5 s x (value x (1 - sustain))^2
	Lfo, //!< 20 s x value^2
	LfoPeriod, //!< 20 s x value, or 0.2 s x value with "LFO frequency x 100" on
};

//! One entry of the knob table. LMMS keeps units and the names of number
//! lists only in its GUI widgets, so the control socket keeps a copy here.
//! The text of the table is English. The key is the plugin and the source text
//! of the knob name, so the table also works in a translated LMMS.
struct ControlKnobTableEntry
{
	//! The name of the instrument or effect plugin. Empty for the knobs of a
	//! track. "*" for a knob of each track and plugin. "lfocontroller" for a
	//! knob of an LFO controller.
	const char* plugin = "";
	//! The source text of the knob name, before the translation. "%1" is a
	//! number, so that one entry is for all oscillators. Empty for a knob with
	//! no name.
	const char* text = "";
	//! The values of "%1" for a plugin that has a source text for each knob,
	//! for example "Volume A1". Empty means 1 to 9.
	std::vector<const char*> variants = {};
	//! For a knob with no name: the class of its parent model, with no namespace
	const char* parent = nullptr;
	//! For a knob with no name: its position among the knobs with no name of
	//! the same parent, from 0. -1 is each position.
	int nameless = -1;
	//! For a knob with no name: the name in the socket. "%1" is the position + 1.
	const char* socketName = nullptr;
	//! For a knob with no name: "%1" in the socket name is the position + 1 of
	//! the parent among the models of the same class with the same parent, for
	//! example the number of an oscillator
	bool parentNumber = false;
	const char* unit = nullptr;
	const char* description = nullptr;
	//! The names of the values from the minimum. The control socket refuses a
	//! value with no name.
	std::vector<const char*> options = {};
	bool unused = false;
	//! The socket does not show the knob, because it is never useful to a client
	bool leftOut = false;
	//! For a knob of a track: the entry is only for a track with this instrument
	const char* instrument = nullptr;
	ControlKnobTime time = ControlKnobTime::None;
};

//! All entries of the knob table
LMMS_EXPORT const std::vector<ControlKnobTableEntry>& controlKnobTable();

//! The table entry of a knob, or nullptr
LMMS_EXPORT const ControlKnobTableEntry* controlKnobTableEntry(const AutomatableModel* knob);

//! What the control socket tells about one knob: the table entry, and the data
//! that follows from the instrument and from the other knobs
struct ControlKnobData
{
	//! The name of a knob with no name
	QString socketName;
	QString unit;
	//! The real time at the current value, for a knob whose value is not a time
	std::optional<double> timeMs;
	QStringList options;
	bool unused = false;
	QString description;
	bool leftOut = false;
};

LMMS_EXPORT ControlKnobData controlKnobData(const AutomatableModel* knob);

//! The description of a group of knobs, for example "Envelopes/LFOs". Empty
//! if the group has none.
LMMS_EXPORT QString controlGroupDescription(const Model* group);

} // namespace lmms

#endif // LMMS_CONTROL_KNOB_TABLE_H
