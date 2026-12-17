/*
 * MacroController.h - a rack controller that holds one value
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

#ifndef LMMS_MACRO_CONTROLLER_H
#define LMMS_MACRO_CONTROLLER_H

#include <atomic>

#include <QStringList>

#include "AutomatableModel.h"
#include "Controller.h"
#include "MidiEventProcessor.h"
#include "MidiPort.h"

namespace lmms
{

//! A controller of the Controller Rack that holds one value, the "Value" knob
//! (0 to 1). Its targets follow this value. set_param, an automation clip, the
//! GUI and its own MIDI input (a hardware knob) can move the value.
//!
//! Pickup: while an automation clip holds "Value", the MIDI input does not write
//! it. Each write that does not come from the MIDI input arms the pickup. While
//! the pickup is armed, a control change does not write the value. The pickup
//! releases when the hardware knob passes the value: the control change changes
//! side of the value, or lands on it within one step (1/127). Thus the knob
//! takes the value with no jump.
//!
//! The Macro saves as a constant LFO controller with the marker macro="1". Thus
//! old builds and upstream LMMS read it as an LFO that holds the Macro value.
class LMMS_EXPORT MacroController : public Controller, public MidiEventProcessor
{
	Q_OBJECT
public:
	explicit MacroController(Model* parent);
	~MacroController() override = default;

	//! The "Value" knob
	FloatModel& valueModel() { return m_valueModel; }
	const FloatModel& valueModel() const { return m_valueModel; }

	//! True if a MIDI control change can set the value
	bool hasMidiInput() const;
	int midiCc() const;
	//! The MIDI channel from 1 to 16, or 0 for all channels
	int midiChannel() const;
	//! The connected input devices of the MIDI input
	QStringList midiInputs() const;
	//! The input devices of the MIDI input that are not in the device list now.
	//! The Macro keeps them, saves them and connects them when they come.
	//! A missing name that contains a comma shows as two or more names.
	QStringList missingMidiInputs() const;
	//! Sets the MIDI input. The audio engine must not run while this changes.
	void setMidiInput(int cc, int channel, const QStringList& devices);
	//! Sets the MIDI input with the chosen devices in the saved form: the names with
	//! commas between them. The audio engine must not run while this changes.
	void setMidiInput(int cc, int channel, const QString& chosenInputs);
	//! Removes the MIDI input. The audio engine must not run while this changes.
	void removeMidiInput();

	void processInEvent(const MidiEvent& event, const TimePos& time = TimePos(), f_cnt_t offset = 0) override;
	void processOutEvent(const MidiEvent&, const TimePos& = TimePos(), f_cnt_t = 0) override {}

	void saveSettings(QDomDocument& doc, QDomElement& element) override;
	void loadSettings(const QDomElement& element) override;
	QString nodeName() const override;

	//! The name of the marker attribute in the saved form
	static constexpr const char* MarkerAttribute = "macro";

public slots:
	gui::ControllerDialog* createDialog(QWidget* parent) override;

private slots:
	//! Connects the chosen devices that are in the new device list
	void connectChosenDevices();

protected:
	//! Goes from the value of the last period to the value of this period
	void updateValueBuffer() override;

private:
	//! Arms the pickup. Any thread can call this.
	void armPickup();
	//! True if a control change with the value @p cc (0 to 127) can write "Value".
	//! Releases the pickup when the knob passes the value. Only for the MIDI thread.
	bool pickUp(int cc);

	FloatModel m_valueModel;
	MidiPort m_midiPort;
	//! All chosen input devices, connected or not, in the saved form: the names
	//! with commas between them
	QString m_chosenInputs;
	float m_lastValue = 0.f;
	//! True while a control change must pass the value before it can write it.
	//! The MIDI thread, the audio thread and the GUI thread use it.
	std::atomic<bool> m_pickupArmed = false;
	//! The value of the last control change (0 to 127), or -1 if unknown. Only the
	//! MIDI thread writes it, and a change of the MIDI input while no event comes.
	std::atomic<int> m_lastCc = -1;
};

} // namespace lmms

#endif // LMMS_MACRO_CONTROLLER_H
