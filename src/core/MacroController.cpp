/*
 * MacroController.cpp - a rack controller that holds one value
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

#include "MacroController.h"

#include <algorithm>
#include <cmath>

#include <QDomElement>

#include "AudioEngine.h"
#include "Engine.h"
#include "MidiClient.h"
#include "MidiController.h"
#include "MidiEvent.h"
#include "ProjectJournal.h"

namespace lmms
{

namespace
{

//! True if @p devices, a saved list with commas between the names, has @p device.
//! Do not split the list: a device name can contain a comma.
bool isInSavedList(const QString& devices, const QString& device)
{
	return QString(',' + devices + ',').contains(',' + device + ',');
}

//! The Macro whose MIDI input writes "Value" on this thread now, if any. A write
//! of "Value" from another source arms the pickup.
thread_local const MacroController* t_midiWriter = nullptr;

//! -1 if @p cc (0 to 127) is below @p value (0 to 1), 1 if above, and 0 if it is
//! on the value within one step
int sideOf(int cc, float value)
{
	const auto difference = static_cast<float>(cc) - value * 127.f;
	// A small tolerance for the float value of a control change
	if (std::abs(difference) <= 1.f + 1e-3f) { return 0; }
	return difference < 0.f ? -1 : 1;
}

} // namespace


MacroController::MacroController(Model* parent) :
	Controller(ControllerType::Macro, parent, tr("Macro")),
	m_valueModel(0.f, 0.f, 1.f, 0.001f, this, tr("Value")),
	m_midiPort(tr("unnamed_macro_controller"), Engine::audioEngine()->midiClient(), this, this,
		MidiPort::Mode::Input)
{
	setSampleExact(true);
	// A new MIDI port has no device. Thus the Macro has no MIDI input yet.
	m_midiPort.setInputController(MidiController::NONE);

	// Any write of "Value" that does not come from the MIDI input arms the pickup.
	// The writer can be on the audio thread, so the slot runs on its thread.
	connect(&m_valueModel, &FloatModel::dataChanged, this,
		[this] { if (t_midiWriter != this) { armPickup(); } }, Qt::DirectConnection);

	// The MIDI port connected first, so it has the new device list when this slot runs
	auto* client = Engine::audioEngine()->midiClient();
	if (!client->isRaw()) { client->connectRPChanged(this, SLOT(connectChosenDevices())); }
}




bool MacroController::hasMidiInput() const
{
	return m_midiPort.inputController() != MidiController::NONE;
}




int MacroController::midiCc() const
{
	return m_midiPort.inputController();
}




int MacroController::midiChannel() const
{
	return m_midiPort.inputChannel();
}




QStringList MacroController::midiInputs() const
{
	auto out = QStringList{};
	const auto& ports = m_midiPort.readablePorts();
	for (auto it = ports.begin(); it != ports.end(); ++it)
	{
		if (it.value()) { out << it.key(); }
	}
	return out;
}




QStringList MacroController::missingMidiInputs() const
{
	// Remove the names in the device list from the saved form. The rest is missing.
	auto rest = QString(',' + m_chosenInputs + ',');
	for (const auto& device : m_midiPort.readablePorts().keys())
	{
		rest.replace(',' + device + ',', ",");
	}
	return rest.split(',', Qt::SkipEmptyParts);
}




void MacroController::setMidiInput(int cc, int channel, const QStringList& devices)
{
	setMidiInput(cc, channel, devices.join(','));
}




void MacroController::setMidiInput(int cc, int channel, const QString& chosenInputs)
{
	// The MIDI input makes no undo step
	auto* journal = Engine::projectJournal();
	const auto journalling = journal->isJournalling();
	journal->setJournalling(false);
	m_midiPort.setInputController(cc);
	m_midiPort.setInputChannel(channel);
	m_chosenInputs = chosenInputs;
	// The position of the new hardware knob is not known
	m_lastCc = -1;
	connectChosenDevices();
	journal->setJournalling(journalling);
}




void MacroController::connectChosenDevices()
{
	// The render thread reads the port subscriptions. The mutex is recursive.
	const auto guard = Engine::audioEngine()->requestChangesGuard();
	for (const auto& device : m_midiPort.readablePorts().keys())
	{
		m_midiPort.subscribeReadablePort(device, isInSavedList(m_chosenInputs, device));
	}
}




void MacroController::removeMidiInput()
{
	setMidiInput(MidiController::NONE, 0, QString{});
}




void MacroController::processInEvent(const MidiEvent& event, const TimePos&, f_cnt_t)
{
	// The MIDI port lets through only the events of the input channel
	if (event.type() != MidiControlChange || !hasMidiInput() || event.controllerNumber() != midiCc()) { return; }

	const auto cc = std::clamp(static_cast<int>(event.controllerValue()), 0, 127);
	if (!pickUp(cc)) { return; }

	// A hardware knob makes no undo step
	const auto journalling = m_valueModel.testAndSetJournalling(false);
	t_midiWriter = this;
	m_valueModel.setValue(static_cast<float>(cc) / 127.f);
	t_midiWriter = nullptr;
	m_valueModel.setJournalling(journalling);
}




void MacroController::armPickup()
{
	m_pickupArmed = true;
}




bool MacroController::pickUp(int cc)
{
	const auto lastCc = m_lastCc.exchange(cc);
	// An automation clip holds the value. Song::processAutomations writes it in
	// each period, so a write here would sound for one period as a scratch.
	if (!m_valueModel.useControllerValue())
	{
		armPickup();
		return false;
	}
	if (!m_pickupArmed) { return true; }

	const auto value = m_valueModel.value();
	const auto side = sideOf(cc, value);
	// The knob passes the value when it lands on it, when it moves away from a
	// place on the value, or when it changes side of the value
	const auto passes = side == 0 || (lastCc >= 0 && sideOf(lastCc, value) != side);
	if (!passes) { return false; }
	m_pickupArmed = false;
	return true;
}




void MacroController::updateValueBuffer()
{
	const auto value = m_valueModel.value();
	if (value != m_lastValue)
	{
		m_valueBuffer.interpolate(m_lastValue, value);
		m_lastValue = value;
	}
	else
	{
		m_valueBuffer.fill(value);
	}
	m_bufferLastUpdated = s_periods;
}




void MacroController::saveSettings(QDomDocument& doc, QDomElement& element)
{
	// The saved form is a constant LFO with fixed values. "Value" is its base value.
	element.setAttribute("type", static_cast<int>(ControllerType::Lfo));
	element.setAttribute("name", name());
	m_valueModel.saveSettings(doc, element, "base");
	element.setAttribute("speed", 2);
	element.setAttribute("amount", 0);
	element.setAttribute("phase", 0);
	element.setAttribute("wave", 0);
	element.setAttribute("multiplier", 0);
	element.setAttribute("userwavefile", QString{});
	element.setAttribute(MarkerAttribute, 1);
	if (hasMidiInput())
	{
		element.setAttribute("midi_cc", midiCc());
		element.setAttribute("midi_channel", midiChannel());
		// The missing devices too, so that a save does not erase them
		element.setAttribute("midi_inputs", m_chosenInputs);
	}
}




void MacroController::loadSettings(const QDomElement& element)
{
	// Controller::loadSettings warns because the saved type is the LFO type
	setName(element.attribute("name"));
	m_valueModel.loadSettings(element, "base");
	m_lastValue = m_valueModel.value();
	// The pickup state is not saved. The position of the hardware knob is not known.
	armPickup();

	const auto guard = Engine::audioEngine()->requestChangesGuard();
	if (!element.hasAttribute("midi_cc"))
	{
		removeMidiInput();
		return;
	}
	// Keep the saved devices that are not connected now (unlike a MIDI port)
	setMidiInput(std::clamp(element.attribute("midi_cc").toInt(), 0, MidiControllerCount - 1),
		std::clamp(element.attribute("midi_channel").toInt(), 0, MidiChannelCount),
		element.attribute("midi_inputs"));
}




QString MacroController::nodeName() const
{
	return "lfocontroller";
}




gui::ControllerDialog* MacroController::createDialog(QWidget*)
{
	// The rack row shows the "Value" knob. The Macro has no dialog.
	return nullptr;
}


} // namespace lmms
