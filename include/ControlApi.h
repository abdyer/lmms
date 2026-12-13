/*
 * ControlApi.h - the methods of the local control socket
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

#ifndef LMMS_CONTROL_API_H
#define LMMS_CONTROL_API_H

#include <functional>
#include <memory>

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>

#include "lmms_export.h"

namespace lmms
{

class Track;
struct ControllerLinkStore;

//! An error that a control method gives back to the client.
//! The codes are the JSON-RPC 2.0 codes and the control socket codes.
struct ControlError
{
	enum Code : int
	{
		ParseError = -32700,
		InvalidRequest = -32600,
		MethodNotFound = -32601,
		InvalidParams = -32602,
		InternalError = -32603,
		NotFound = -32010,
		Busy = -32011,
		NotAllowed = -32012,
	};

	int code = InternalError;
	QString message;
	QJsonObject data;
};

//! The methods of the local control socket, without the socket.
//!
//! ControlApi takes one parsed request (a method name and its params) and gives
//! a result object or a ControlError. It reads and changes the current Song.
//! It does not know about sockets, JSON-RPC framing or tokens. Call it only
//! from the main thread.
//!
//! Objects are addressed by a handle ("<gen>:<kind>:<journal id>") or by a
//! path (for example tracks/"Bass"/knobs/"Volume"). The gen changes each time
//! the project is cleared, so old handles become stale.
class LMMS_EXPORT ControlApi : public QObject
{
	Q_OBJECT
public:
	struct Reply
	{
		bool ok = false;
		QJsonObject result;
		ControlError error;
	};

	explicit ControlApi(QObject* parent = nullptr);

	//! Runs one method. It never throws.
	Reply call(const QString& method, const QJsonObject& params);

	//! The generation of the current project. It changes at each project load.
	QString gen() const { return m_gen; }

	//! The names of all methods that call() accepts.
	static QStringList methods();

	//! Sets the function that removes the views of a track before the track is
	//! deleted (remove_track, and a track whose plugin did not load). The GUI
	//! sets it. Without it, only the track itself is deleted.
	void setTrackViewRemover(std::function<void(Track*)> remover) { m_trackViewRemover = std::move(remover); }

	//! The functions that change the mixer through the mixer window, so that the
	//! window shows each change. The GUI sets them. Without them, the methods
	//! change the Mixer directly.
	struct MixerViewHooks
	{
		//! Adds a channel at the end and gives its number
		std::function<int()> addChannel;
		//! Removes a channel that is not the master
		std::function<void(int)> removeChannel;
		//! Moves a channel one place to the left
		std::function<void(int)> moveChannelLeft;
		//! Shows the names and the sends of all channels again
		std::function<void()> refresh;
	};

	//! Sets the mixer window hooks. With the hooks set, the mixer window also
	//! connects the solo knobs to Mixer::toggledSolo(), so the methods do not call it.
	void setMixerViewHooks(MixerViewHooks hooks) { m_mixerViewHooks = std::move(hooks); }

	//! The functions that read and end a recovered session (a song that LMMS
	//! recovered after a crash and that is not saved yet). The GUI sets them.
	//! Without them, the session is never a recovered session.
	struct SessionHooks
	{
		//! True if the session is a recovered session
		std::function<bool()> isRecovered;
		//! Ends the recovered session, as the "Discard" answer in the GUI does
		std::function<void()> discardRecovery;
	};

	//! Sets the session hooks. open_project uses them.
	void setSessionHooks(SessionHooks hooks) { m_sessionHooks = std::move(hooks); }

private:
	void newGen();

	QString m_gen;
	//! The Peak Controller links that an undo, a redo or remove_effect cut, so
	//! that a later undo or redo can make them again. New and Open clear it.
	std::shared_ptr<ControllerLinkStore> m_links;
	std::function<void(Track*)> m_trackViewRemover;
	MixerViewHooks m_mixerViewHooks;
	SessionHooks m_sessionHooks;
};

} // namespace lmms

#endif // LMMS_CONTROL_API_H
