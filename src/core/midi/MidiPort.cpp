/*
 * MidiPort.cpp - abstraction of MIDI-ports which are part of LMMS's MIDI-
 *                sequencing system
 *
 * Copyright (c) 2005-2014 Tobias Doerffel <tobydox/at/users.sourceforge.net>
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

#include <QDomElement>

#include "MidiPort.h"
#include "AudioEngine.h"
#include "Engine.h"
#include "MidiClient.h"
#include "MidiDummy.h"
#include "MidiEventProcessor.h"
#include "Note.h"
#include "Song.h"
#include "MidiController.h"


namespace lmms
{


static MidiDummy s_dummyClient;


namespace
{

//! Prevents undo steps for a model during its lifetime
class JournallingBlocker
{
public:
	explicit JournallingBlocker(JournallingObject& object)
		: m_object{object}
		, m_wasJournalling{object.testAndSetJournalling(false)}
	{
	}

	~JournallingBlocker() { m_object.setJournalling(m_wasJournalling); }

	JournallingBlocker(const JournallingBlocker&) = delete;
	JournallingBlocker& operator=(const JournallingBlocker&) = delete;

private:
	JournallingObject& m_object;
	const bool m_wasJournalling;
};


//! True if @p ports, a saved list with commas between the names, has the device @p port.
//! Do not split the list: a device name can contain a comma.
bool isInSavedList(const QString& ports, const QString& port)
{
	return QString(',' + ports + ',').contains(',' + port + ',');
}

} // namespace



MidiPort::MidiPort( const QString& name,
					MidiClient* client,
					MidiEventProcessor* eventProcessor,
					Model* parent,
					Mode mode ) :
	Model( parent ),
	m_readablePortsMenu( nullptr ),
	m_writablePortsMenu( nullptr ),
	m_midiClient( client ),
	m_midiEventProcessor( eventProcessor ),
	m_mode( mode ),
	m_inputChannelModel( 0, 0, MidiChannelCount, this, tr( "Input channel" ) ),
	m_outputChannelModel( 1, 0, MidiChannelCount, this, tr( "Output channel" ) ),
	m_inputControllerModel(MidiController::NONE, MidiController::NONE, MidiControllerCount - 1, this, tr( "Input controller" )),
	m_outputControllerModel(MidiController::NONE, MidiController::NONE, MidiControllerCount - 1, this, tr( "Output controller" )),
	m_fixedInputVelocityModel( -1, -1, MidiMaxVelocity, this, tr( "Fixed input velocity" ) ),
	m_fixedOutputVelocityModel( -1, -1, MidiMaxVelocity, this, tr( "Fixed output velocity" ) ),
	m_fixedOutputNoteModel( -1, -1, MidiMaxKey, this, tr( "Fixed output note" ) ),
	m_outputProgramModel( 1, 1, MidiProgramCount, this, tr( "Output MIDI program" ) ),
	m_baseVelocityModel( MidiMaxVelocity/2, 1, MidiMaxVelocity, this, tr( "Base velocity" ) ),
	m_readableModel( false, this, tr( "Receive MIDI-events" ) ),
	m_writableModel( false, this, tr( "Send MIDI-events" ) )
{
	m_midiClient->addPort( this );

	{
		// A new port makes no undo step
		const auto readableBlocker = JournallingBlocker{m_readableModel};
		const auto writableBlocker = JournallingBlocker{m_writableModel};
		m_readableModel.setValue( m_mode == Mode::Input || m_mode == Mode::Duplex );
		m_writableModel.setValue( m_mode == Mode::Output || m_mode == Mode::Duplex );
	}

	connect( &m_readableModel, SIGNAL(dataChanged()),
			this, SLOT(updateMidiPortMode()), Qt::DirectConnection );
	connect( &m_writableModel, SIGNAL(dataChanged()),
			this, SLOT(updateMidiPortMode()), Qt::DirectConnection );
	connect( &m_outputProgramModel, SIGNAL(dataChanged()),
			this, SLOT(updateOutputProgram()), Qt::DirectConnection );
	connect(&m_inputChannelModel, SIGNAL(dataChanged()),
			this, SLOT(updateInputChannel()), Qt::DirectConnection);


	// when using with non-raw-clients we can provide buttons showing
	// our port-menus when being clicked
	if( m_midiClient->isRaw() == false )
	{
		updateReadablePorts();
		updateWritablePorts();

		// we want to get informed about port-changes!
		m_midiClient->connectRPChanged( this, SLOT(updateReadablePorts()));
		m_midiClient->connectWPChanged( this, SLOT(updateWritablePorts()));
	}

	updateMidiPortMode();
}




MidiPort::~MidiPort()
{
	// The event processor owns this port. Thus the destructor of the processor runs now too.
	m_isBeingDestroyed = true;

	// unsubscribe ports
	m_readableModel.setValue( false );
	m_writableModel.setValue( false );

	// and finally unregister ourself
	m_midiClient->removePort( this );
}




void MidiPort::setName( const QString& name )
{
	setDisplayName( name );
	m_midiClient->applyPortName( this );
}




void MidiPort::setMode( Mode mode )
{
	m_mode = mode;
	m_midiClient->applyPortMode( this );
}




void MidiPort::processInEvent( const MidiEvent& event, const TimePos& time )
{
	// mask event
	if( isInputEnabled() &&
		( inputChannel() == 0 || inputChannel()-1 == event.channel() ) )
	{
		MidiEvent inEvent = event;
		if( event.type() == MidiNoteOn ||
			event.type() == MidiNoteOff ||
			event.type() == MidiKeyPressure )
		{
			if( inEvent.key() < 0 || inEvent.key() >= NumKeys )
			{
				return;
			}

			if( fixedInputVelocity() >= 0 && inEvent.velocity() > 0 )
			{
				inEvent.setVelocity( fixedInputVelocity() );
			}
		}

		m_midiEventProcessor->processInEvent( inEvent, time );
	}
}




void MidiPort::processOutEvent( const MidiEvent& event, const TimePos& time )
{
	// When output is enabled, route midi events if the selected channel matches
	// the event channel or if there's no selected channel (value 0, represented by "--")
	if( isOutputEnabled() && ( outputChannel() == 0 || realOutputChannel() == event.channel() ) )
	{
		MidiEvent outEvent = event;

		if( fixedOutputVelocity() >= 0 && event.velocity() > 0 &&
			( event.type() == MidiNoteOn || event.type() == MidiKeyPressure ) )
		{
			outEvent.setVelocity( fixedOutputVelocity() );
		}

		if( fixedOutputNote() >= 0 &&
			( event.type() == MidiNoteOn || event.type() == MidiNoteOff || event.type() == MidiKeyPressure ) )
		{
			outEvent.setKey( fixedOutputNote() );
		}

		// Send a note-off as a note-on with velocity 0. MIDI gives both the same meaning, but some
		// devices ignore a note-off. For example, a pad light of the first APC Key 25 stays on.
		if (outEvent.type() == MidiNoteOff)
		{
			outEvent.setType(MidiNoteOn);
			outEvent.setVelocity(0);
		}

		m_midiClient->processOutEvent( outEvent, time, this );
	}
}




void MidiPort::saveSettings( QDomDocument& doc, QDomElement& thisElement )
{
	m_inputChannelModel.saveSettings( doc, thisElement, "inputchannel" );
	m_outputChannelModel.saveSettings( doc, thisElement, "outputchannel" );
	m_inputControllerModel.saveSettings( doc, thisElement, "inputcontroller" );
	m_outputControllerModel.saveSettings( doc, thisElement, "outputcontroller" );
	m_fixedInputVelocityModel.saveSettings( doc, thisElement, "fixedinputvelocity" );
	m_fixedOutputVelocityModel.saveSettings( doc, thisElement, "fixedoutputvelocity" );
	m_fixedOutputNoteModel.saveSettings( doc, thisElement, "fixedoutputnote" );
	m_outputProgramModel.saveSettings( doc, thisElement, "outputprogram" );
	m_baseVelocityModel.saveSettings( doc, thisElement, "basevelocity" );
	m_readableModel.saveSettings( doc, thisElement, "readable" );
	m_writableModel.saveSettings( doc, thisElement, "writable" );

	// With a raw driver, automatic assignment only turns on the switch. Do not save that.
	const bool switchIsAutomatic = m_isAutomaticallyAssigned && m_automaticPort.isEmpty() && !m_automaticIsChosen;
	if (switchIsAutomatic)
	{
		// The model writes an element if it is automated, and an attribute if not
		if (thisElement.hasAttribute("readable"))
		{
			thisElement.setAttribute("readable", 0);
		}
		else
		{
			thisElement.firstChildElement("readable").setAttribute("value", 0);
		}
	}

	if (isInputEnabled() && !switchIsAutomatic)
	{
		thisElement.setAttribute("inports", chosenReadablePorts().join(','));
	}

	if( isOutputEnabled() )
	{
		QString wp;
		for( Map::ConstIterator it = m_writablePorts.begin(); it != m_writablePorts.end(); ++it )
		{
			if( it.value() )
			{
				wp += it.key() + ",";
			}
		}
		// cut off comma
		if( wp.length() > 0 )
		{
			wp.truncate( wp.length() - 1 );
		}
		thisElement.setAttribute( "outports", wp );
	}
}




void MidiPort::loadSettings( const QDomElement& thisElement )
{
	m_inputChannelModel.loadSettings( thisElement, "inputchannel" );
	m_outputChannelModel.loadSettings( thisElement, "outputchannel" );
	m_inputControllerModel.loadSettings( thisElement, "inputcontroller" );
	m_outputControllerModel.loadSettings( thisElement, "outputcontroller" );
	m_fixedInputVelocityModel.loadSettings( thisElement, "fixedinputvelocity" );
	m_fixedOutputVelocityModel.loadSettings( thisElement, "fixedoutputvelocity" );
	m_fixedOutputNoteModel.loadSettings( thisElement, "fixedoutputnote" );
	m_outputProgramModel.loadSettings( thisElement, "outputprogram" );
	m_baseVelocityModel.loadSettings( thisElement, "basevelocity" );

	// An undo also comes here. The render thread reads the output connections.
	const auto guard = Engine::audioEngine()->requestChangesGuard();
	loadReadable(thisElement);
	m_writableModel.loadSettings( thisElement, "writable" );

	// restore connections

	if( isInputEnabled() )
	{
		const auto chosen = thisElement.attribute("inports");
		for (const auto& port : m_readablePorts.keys())
		{
			chooseReadablePort(port, isInSavedList(chosen, port));
		}
	}

	if( isOutputEnabled() )
	{
		const auto chosen = thisElement.attribute("outports");
		for (const auto& port : m_writablePorts.keys())
		{
			subscribeWritablePort(port, isInSavedList(chosen, port));
		}
	}

	if( thisElement.hasAttribute( "basevelocity" ) == false )
	{
		// for projects created by LMMS < 0.9.92 there's no value for the base
		// velocity and for compat reasons we have to stick with maximum velocity
		// which did not allow note volumes > 100%
		m_baseVelocityModel.setValue( MidiMaxVelocity );
	}
}





void MidiPort::loadReadable(const QDomElement& thisElement)
{
	if (!m_isAutomaticallyAssigned)
	{
		m_readableModel.loadSettings(thisElement, "readable");
		return;
	}

	// The automatic connection needs the switch, and the settings must not change that
	// connection. So the switch stays on, and nobody gets a signal.
	const auto journallingBlocker = JournallingBlocker(m_readableModel);
	const auto signalBlocker = QSignalBlocker(m_readableModel);
	m_readableModel.loadSettings(thisElement, "readable");
	if (m_automaticPort.isEmpty())
	{
		m_automaticIsChosen = m_readableModel.value();
	}
	m_readableModel.setValue(true);
}




void MidiPort::subscribeReadablePort( const QString& port, bool subscribe )
{
	if (!subscribe && m_isAutomaticallyAssigned && port == m_automaticPort)
	{
		const bool wasChosen = m_automaticIsChosen;
		clearAutomaticAssignment();
		connectReadablePort(port, false);
		if (wasChosen)
		{
			setSongModified();
		}
		return;
	}
	chooseReadablePort(port, subscribe);
}




void MidiPort::chooseReadablePort(const QString& port, bool choose)
{
	if (isReadablePortChosen(port) == choose)
	{
		return;
	}
	if (m_isAutomaticallyAssigned && port == m_automaticPort)
	{
		// the device is connected already, and stays connected
		m_automaticIsChosen = choose;
	}
	else
	{
		connectReadablePort(port, choose);
	}
	setSongModified();
}




QStringList MidiPort::chosenReadablePorts() const
{
	auto ports = m_readablePorts.keys(true);
	if (!m_automaticIsChosen)
	{
		ports.removeAll(m_automaticPort);
	}
	return ports;
}




bool MidiPort::isReadablePortChosen(const QString& port) const
{
	return chosenReadablePorts().contains(port);
}




void MidiPort::assignAutomatically(const QString& port)
{
	const bool isRaw = m_midiClient->isRaw();
	const auto device = isRaw ? QString{} : port;
	if (m_isAutomaticallyAssigned && m_automaticPort == device)
	{
		return;
	}
	removeAutomaticAssignment();

	// The user did not ask for this connection, so it must not be an undo step
	const auto blocker = JournallingBlocker(m_readableModel);
	m_isChangingAutomatically = true;
	const bool wasChosen = isRaw ? isReadable() : m_readablePorts.value(device);
	if (isRaw)
	{
		m_readableModel.setValue(true);
	}
	else
	{
		connectReadablePort(device, true);
	}
	m_isAutomaticallyAssigned = true;
	m_automaticPort = device;
	m_automaticIsChosen = wasChosen;
	m_isChangingAutomatically = false;
}




void MidiPort::removeAutomaticAssignment()
{
	if (!m_isAutomaticallyAssigned)
	{
		return;
	}
	const auto device = m_automaticPort;
	const bool isChosen = m_automaticIsChosen;
	clearAutomaticAssignment();
	if (isChosen)
	{
		return;
	}

	const auto blocker = JournallingBlocker(m_readableModel);
	m_isChangingAutomatically = true;
	if (device.isEmpty())
	{
		m_readableModel.setValue(false);
	}
	else
	{
		connectReadablePort(device, false);
	}
	m_isChangingAutomatically = false;
}




void MidiPort::clearAutomaticAssignment()
{
	m_isAutomaticallyAssigned = false;
	m_automaticPort.clear();
	m_automaticIsChosen = false;
}




void MidiPort::connectReadablePort(const QString& port, bool connect)
{
	if (m_readablePorts.value(port) == connect)
	{
		return;
	}
	m_readablePorts[port] = connect;

	// make sure, MIDI-port is configured for input
	if (connect && !isInputEnabled())
	{
		// the undo step of the port also has the switch
		const auto blocker = JournallingBlocker(m_readableModel);
		m_readableModel.setValue( true );
	}

	m_midiClient->subscribeReadablePort(this, port, connect);

	if (!connect)
	{
		endHeldNotes();
	}
	emit readablePortsChanged();
}




void MidiPort::endHeldNotes()
{
	if (!m_isBeingDestroyed)
	{
		m_midiEventProcessor->endHeldNotes();
	}
}




void MidiPort::subscribeWritablePort( const QString& port, bool subscribe )
{
	if (m_writablePorts.value(port) == subscribe)
	{
		return;
	}
	m_writablePorts[port] = subscribe;

	// make sure, MIDI-port is configured for output
	if( subscribe == true && !isOutputEnabled() )
	{
		const auto blocker = JournallingBlocker(m_writableModel);
		m_writableModel.setValue( true );
	}
	m_midiClient->subscribeWritablePort( this, port, subscribe );
	emit writablePortsChanged();
	setSongModified();
}




void MidiPort::updateMidiPortMode()
{
	// this small lookup-table makes everything easier
	static const Mode modeTable[2][2] =
	{
		{ Mode::Disabled, Mode::Output },
		{ Mode::Input, Mode::Duplex }
	} ;
	const bool wasInputEnabled = isInputEnabled();
	setMode( modeTable[m_readableModel.value()][m_writableModel.value()] );

	// check whether we have to dis-check items in connection-menu
	if( !isInputEnabled() )
	{
		clearAutomaticAssignment();
		for (const auto& port : m_readablePorts.keys(true))
		{
			connectReadablePort(port, false);
		}
		// a raw driver has no device to disconnect
		if (wasInputEnabled)
		{
			endHeldNotes();
		}
	}

	if( !isOutputEnabled() )
	{
		for (const auto& port : m_writablePorts.keys(true))
		{
			subscribeWritablePort(port, false);
		}
	}

	emit readablePortsChanged();
	emit writablePortsChanged();
	emit modeChanged();

	setSongModified();
}




void MidiPort::setSongModified()
{
	if (!m_isChangingAutomatically && Engine::getSong())
	{
		Engine::getSong()->setModified();
	}
}




void MidiPort::updateReadablePorts()
{
	// first save all selected ports
	QStringList selectedPorts;
	for( Map::ConstIterator it = m_readablePorts.begin(); it != m_readablePorts.end(); ++it )
	{
		if( it.value() )
		{
			selectedPorts.push_back( it.key() );
		}
	}

	m_readablePorts.clear();
	const QStringList& wp = m_midiClient->readablePorts();
	// now insert new ports and restore selections
	for (const auto& port : wp)
	{
		m_readablePorts[port] = (selectedPorts.indexOf(port) != -1);
	}
	if (!m_automaticPort.isEmpty() && !m_readablePorts.contains(m_automaticPort))
	{
		clearAutomaticAssignment();
	}

	emit readablePortsChanged();
}




void MidiPort::updateWritablePorts()
{
	// first save all selected ports
	QStringList selectedPorts;
	for( Map::ConstIterator it = m_writablePorts.begin(); it != m_writablePorts.end(); ++it )
	{
		if( it.value() )
		{
			selectedPorts.push_back( it.key() );
		}
	}

	m_writablePorts.clear();
	const QStringList & wp = m_midiClient->writablePorts();
	// now insert new ports and restore selections
	for (const auto& port : wp)
	{
		m_writablePorts[port] = (selectedPorts.indexOf(port) != -1);
	}

	emit writablePortsChanged();
}




void MidiPort::updateOutputProgram()
{
	processOutEvent( MidiEvent( MidiProgramChange, realOutputChannel(), outputProgram()-1 ) );
}




void MidiPort::updateInputChannel()
{
	// the port now drops the note-offs of the old channel
	if (isInputEnabled())
	{
		endHeldNotes();
	}
}




void MidiPort::invalidateCilent()
{
	m_midiClient = &s_dummyClient;
}


} // namespace lmms
