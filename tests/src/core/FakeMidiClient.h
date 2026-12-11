/*
 * FakeMidiClient.h - a MIDI client with a device list, for tests without MIDI hardware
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

#ifndef LMMS_FAKE_MIDI_CLIENT_H
#define LMMS_FAKE_MIDI_CLIENT_H

#include <QMap>
#include <QObject>
#include <QStringList>
#include <mutex>
#include <utility>
#include <vector>

#include "MidiClient.h"
#include "MidiPort.h"

namespace lmms
{

//! A MIDI client with a device list, but no hardware.
//! Give it to AudioEngine::setMidiClient() before you make the tracks.
class FakeMidiClient : public QObject, public MidiClient
{
	Q_OBJECT
public:
	struct Sent
	{
		QString device;
		MidiEvent event;
	};

	FakeMidiClient(QStringList inputs, QStringList outputs)
		: m_inputs(std::move(inputs))
		, m_outputs(std::move(outputs))
	{
	}

	QStringList readablePorts() const override { return m_inputs; }
	QStringList writablePorts() const override { return m_outputs; }

	void subscribeReadablePort(MidiPort* port, const QString& device, bool subscribe) override
	{
		change(m_inputSubs, port, device, subscribe);
	}

	void subscribeWritablePort(MidiPort* port, const QString& device, bool subscribe) override
	{
		change(m_outputSubs, port, device, subscribe);
	}

	void removePort(MidiPort* port) override
	{
		for (auto& ports : m_inputSubs) { ports.removeAll(port); }
		for (auto& ports : m_outputSubs) { ports.removeAll(port); }
		MidiClient::removePort(port);
	}

	void processOutEvent(const MidiEvent& event, const TimePos&, const MidiPort* port) override
	{
		const auto lock = std::lock_guard{m_sentMutex}; // the render threads call this
		for (auto it = m_outputSubs.cbegin(); it != m_outputSubs.cend(); ++it)
		{
			if (it.value().contains(const_cast<MidiPort*>(port))) { m_sent.push_back({it.key(), event}); }
		}
	}

	void connectRPChanged(QObject* receiver, const char* slot) override
	{
		connect(this, SIGNAL(inputsChanged()), receiver, slot);
	}

	void connectWPChanged(QObject* receiver, const char* slot) override
	{
		connect(this, SIGNAL(outputsChanged()), receiver, slot);
	}

	//! Acts as if @p device sent @p event
	void receive(const QString& device, const MidiEvent& event)
	{
		for (auto* port : m_inputSubs.value(device)) { port->processInEvent(event); }
	}

	//! Gives the input devices that are connected to @p port
	QStringList inputsOf(MidiPort* port) const { return devicesOf(m_inputSubs, port); }

	//! Gives the output devices that are connected to @p port
	QStringList outputsOf(MidiPort* port) const { return devicesOf(m_outputSubs, port); }

	void setInputs(QStringList inputs)
	{
		m_inputs = std::move(inputs);
		emit inputsChanged();
	}

	std::vector<Sent> sent()
	{
		const auto lock = std::lock_guard{m_sentMutex};
		return m_sent;
	}

signals:
	void inputsChanged();
	void outputsChanged();

private:
	using Subs = QMap<QString, QList<MidiPort*>>;

	static void change(Subs& subs, MidiPort* port, const QString& device, bool subscribe)
	{
		subs[device].removeAll(port);
		if (subscribe) { subs[device].append(port); }
	}

	static QStringList devicesOf(const Subs& subs, MidiPort* port)
	{
		auto devices = QStringList{};
		for (auto it = subs.cbegin(); it != subs.cend(); ++it)
		{
			if (it.value().contains(port)) { devices.append(it.key()); }
		}
		return devices;
	}

	QStringList m_inputs;
	QStringList m_outputs;
	Subs m_inputSubs;
	Subs m_outputSubs;
	std::mutex m_sentMutex;
	std::vector<Sent> m_sent;
};

} // namespace lmms

#endif // LMMS_FAKE_MIDI_CLIENT_H
