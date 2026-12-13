/*
 * MidiApple.h - Apple raw MIDI client
 *
 * Copyright (c) 2005-2014 Tobias Doerffel <tobydox/at/users.sourceforge.net>
 * Copyright (c) 2015 Maurizio Lo Bosco (rageboge on github)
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

#ifndef LMMS_MIDI_APPLE_H
#define LMMS_MIDI_APPLE_H

#include "lmmsconfig.h"

#ifdef LMMS_BUILD_APPLE

#include "MidiClient.h"
#include "MidiPort.h"
#include <CoreMIDI/CoreMIDI.h>
#include <functional>
#include <mutex>


class QLineEdit;


namespace lmms
{

class AudioEngine;

class MidiApple : public QObject, public MidiClient
{
	Q_OBJECT
public:
	//! Makes the CoreMIDI client. It gives the status of CoreMIDI, and puts the
	//! client into its argument.
	using CreateClient = std::function<OSStatus(MIDIClientRef*)>;

	explicit MidiApple(AudioEngine& audioEngine);
	//! For tests: uses createClient in place of MIDIClientCreate
	MidiApple(AudioEngine& audioEngine, CreateClient createClient);

	//! The argument that starts LMMS as the CoreMIDI helper (see runHelper)
	static constexpr const char* HelperArgument = "--coremidi-helper";

	//! Sets the program that MidiApple starts as the helper before it makes its
	//! client. main() gives the LMMS executable. Empty (the default): no helper.
	static void setHelperProgram(const QString& program);

	//! Starts program with HelperArgument and waits until it exits, but not longer
	//! than timeoutMs: then it stops the program. Returns true if the program
	//! exits with status 0.
	//!
	//! Why: the MIDI server of macOS does its idle exit about 5 s after its last
	//! client. If the first CoreMIDI call of a process falls on that exit, all
	//! CoreMIDI calls of the process fail. A helper process that connects first
	//! either restarts the idle time of the server, or takes the failure itself.
	//! In both cases the next process connects without the error.
	static bool runHelper(const QString& program, int timeoutMs);

	//! The work of the helper process: makes a CoreMIDI client and returns the
	//! exit status (0: CoreMIDI connected).
	static int helperMain();
	virtual ~MidiApple();

	inline static QString probeDevice()
	{
		return QString(); // no midi device name
	}

	inline static QString name()
	{
		return QT_TRANSLATE_NOOP( "MidiSetupWidget", "Apple MIDI" );
	}
	inline static QString configSection()
	{
		return QString(); // no configuration settings
	}
	
	virtual void processOutEvent( const MidiEvent & _me,
								const TimePos & _time,
								const MidiPort * _port );
	
	virtual void applyPortMode( MidiPort * _port );
	virtual void removePort( MidiPort * _port );


	// list devices as ports
	virtual QStringList readablePorts() const
	{
		return m_inputDevices.keys();
	}

	virtual QStringList writablePorts() const
	{
		return m_outputDevices.keys();
	}

	// return name of port which specified MIDI event came from
	virtual QString sourcePortName( const MidiEvent & ) const;

	// (un)subscribe given MidiPort to/from destination-port
	virtual void subscribeReadablePort( MidiPort * _port,
									const QString & _dest,
									bool _subscribe = true );

	virtual void subscribeWritablePort( MidiPort * _port,
									const QString & _dest,
									bool _subscribe = true );

	virtual void connectRPChanged( QObject * _receiver,
									const char * _member )
	{
		connect( this, SIGNAL( readablePortsChanged() ),
				_receiver, _member );
	}


	virtual void connectWPChanged( QObject * _receiver,
									const char * _member )
	{
		connect( this, SIGNAL( writablePortsChanged() ),
				_receiver, _member );
	}


	virtual bool isRaw() const
	{
		return false;
	}


private:// slots:
	//! Stops the callbacks, then takes the audio guard. Do not call it while you hold
	//! the audio guard: the callback can wait for the guard, and the stop then waits for
	//! the callback.
	void updateDeviceList();


private:
	//! The object that CoreMIDI gives to ReadCallback. It stays in memory after
	//! the client is deleted, because CoreMIDI can still start a callback then.
	struct CallbackGate
	{
		//! A callback holds this mutex until it returns. A callback takes it before
		//! the lock of the audio engine, so never take it while you hold that lock.
		//! It does not protect the tables: the lock of the audio engine does that.
		std::mutex mutex;
		MidiApple* client = nullptr; //!< null: the callback ignores its messages
	};

	void startCallbacks();
	//! Waits for a callback that runs now. The caller must not hold the lock of
	//! the audio engine.
	void stopCallbacks();

	//! Makes the CoreMIDI client if there is none. On an error, sets the driver
	//! error and returns false.
	bool openClient();
	void openDevices();
	void closeDevices();
	void openMidiReference( MIDIEndpointRef reference, QString refName,bool isIn );
	void midiInClose( MIDIEndpointRef reference );
	static void NotifyCallback( const MIDINotification *message, void *refCon );
	static void ReadCallback( const MIDIPacketList *pktlist, void *readProcRefCon, void *srcConnRefCon );
	void HandleReadCallback( const MIDIPacketList *pktlist, void *srcConnRefCon );
	void notifyMidiPortList( MidiPortList portList, MidiEvent midiEvent);
	char * getFullName( MIDIEndpointRef &endpoint_ref );
	void sendMidiOut( MIDIEndpointRef & endPointRef, const MidiEvent& event );
	MIDIPacketList createMidiPacketList( const MidiEvent& event );

	//! The engine that owns this client. Do not use Engine::audioEngine() here:
	//! it is already null when the engine deletes its MIDI client.
	AudioEngine& m_audioEngine;
	CallbackGate* const m_callbackGate;
	const CreateClient m_createClient;

	MIDIClientRef mClient = 0;
	QMap<QString, MIDIEndpointRef> m_inputDevices;
	QMap<QString, MIDIEndpointRef> m_outputDevices;
	QMap<MIDIEndpointRef, MIDIPortRef> m_sourcePortRef;

	// subscriptions, protected by the lock of the audio engine
	using SubMap = QMap<QString, MidiPortList>;
	SubMap m_inputSubs;
	SubMap m_outputSubs;

signals:
	void readablePortsChanged();
	void writablePortsChanged();

} ;


} // namespace lmms

#endif // LMMS_BUILD_APPLE

#endif // LMMS_MIDI_APPLE_H
