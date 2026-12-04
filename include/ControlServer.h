/*
 * ControlServer.h - the local control socket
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

#ifndef LMMS_CONTROL_SERVER_H
#define LMMS_CONTROL_SERVER_H

#include <functional>
#include <memory>
#include <vector>

#include <QByteArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QString>

#include "lmms_export.h"

class QLocalServer;
class QLocalSocket;
class QLockFile;

namespace lmms
{

class ControlApi;

//! The local control socket: a QLocalServer in front of ControlApi.
//!
//! Each line from a client is one JSON-RPC 2.0 request. The first request must
//! be "hello" with the token from the connection file <name>.json. The server
//! keeps <name>.json, <name>.lock and (on Unix) <name>.sock in one per-user
//! runtime folder. Use it only from the main thread.
class LMMS_EXPORT ControlServer : public QObject
{
	Q_OBJECT
public:
	static constexpr int Protocol = 1;
	static constexpr int MaxClients = 8;
	static constexpr qsizetype MaxLineLength = 1024 * 1024;

	struct Options
	{
		//! The name of the server. It must match [A-Za-z0-9_-]{1,32}.
		QString name = QStringLiteral("control");
		//! The folder for the server files. Empty means defaultRuntimeFolder().
		QString runtimeFolder;
		//! The time that a client has to send a correct "hello", in milliseconds.
		int helloTimeLimit = 5000;
		//! Returns true when LMMS cannot take a request now. Empty means the
		//! normal test: a project load or a modal dialog.
		std::function<bool()> busy;
	};

	explicit ControlServer(Options options, QObject* parent = nullptr);
	~ControlServer() override;

	//! Starts to listen. On failure, errorString() gives the reason.
	bool listen();
	//! Closes all connections and removes the server files.
	void close();
	bool isListening() const;

	QString errorString() const { return m_error; }
	//! The full platform address of the socket (a path, or \\.\pipe\...).
	QString socketAddress() const;
	QString runtimeFolder() const { return m_folder; }
	QString connectionFilePath() const;

	//! The methods. The GUI uses it to set the hooks of ControlApi.
	ControlApi& api() { return *m_api; }

	static QString defaultRuntimeFolder();
	static bool isValidName(const QString& name);

private:
	struct Connection;

	bool prepareFolder();
	bool writeConnectionFile();
	void removeFiles();
	void acceptConnections();
	void readFrom(Connection* connection);
	void handleLine(Connection* connection, const QByteArray& line);
	QJsonObject hello(Connection* connection, const QJsonValue& id, const QJsonObject& params);
	void send(Connection* connection, const QJsonObject& message);
	void dropConnection(Connection* connection);
	Connection* findConnection(QLocalSocket* socket) const;
	bool isBusy() const;

	Options m_options;
	QString m_folder;
	QString m_error;
	QByteArray m_token;
	QLocalServer* m_server = nullptr;
	std::unique_ptr<QLockFile> m_lock;
	std::unique_ptr<ControlApi> m_api;
	std::vector<std::unique_ptr<Connection>> m_connections;
	bool m_inRequest = false;
};

} // namespace lmms

#endif // LMMS_CONTROL_SERVER_H
