/*
 * ControlServer.cpp - the local control socket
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

#include "ControlServer.h"

#include <algorithm>

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QTimer>

#include "ControlApi.h"
#include "Engine.h"
#include "lmmsconfig.h"
#include "lmmsversion.h"
#include "Song.h"

#ifndef LMMS_BUILD_WIN32
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace lmms
{

namespace
{

QByteArray randomHex(int bytes)
{
	auto data = QByteArray(bytes, Qt::Uninitialized);
	for (auto& byte : data) { byte = static_cast<char>(QRandomGenerator::system()->bounded(256)); }
	return data.toHex();
}

//! Compares two byte strings in a time that does not depend on where they differ
bool equalInConstantTime(const QByteArray& a, const QByteArray& b)
{
	if (a.size() != b.size()) { return false; }
	auto diff = 0;
	for (auto i = decltype(a.size()){0}; i < a.size(); ++i) { diff |= a[i] ^ b[i]; }
	return diff == 0;
}

QJsonObject errorMessage(const QJsonValue& id, int code, const QString& message, const QJsonObject& data = {})
{
	auto error = QJsonObject{{"code", code}, {"message", message}};
	if (!data.isEmpty()) { error["data"] = data; }
	return {{"jsonrpc", "2.0"}, {"id", id}, {"error", error}};
}

QJsonObject resultMessage(const QJsonValue& id, const QJsonObject& result)
{
	return {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
}

enum ConnectionError : int
{
	TooManyConnections = -32001,
	NotAuthenticated = -32002,
	InvalidToken = -32003,
	UnsupportedProtocol = -32004,
};

} // namespace

struct ControlServer::Connection
{
	QLocalSocket* socket = nullptr;
	QTimer* helloTimer = nullptr;
	QByteArray buffer;
	bool authenticated = false;
	//! True while readFrom() takes lines from the buffer. A method can run the
	//! event loop, and then readyRead must not start a second reader.
	bool reading = false;
	//! True when the server closes the connection after its last reply
	bool closing = false;
};

ControlServer::ControlServer(Options options, QObject* parent)
	: QObject{parent}
	, m_options{std::move(options)}
	, m_api{std::make_unique<ControlApi>()}
{
	m_folder = m_options.runtimeFolder.isEmpty() ? defaultRuntimeFolder() : m_options.runtimeFolder;
}

ControlServer::~ControlServer()
{
	close();
}

bool ControlServer::listen()
{
	if (isListening()) { return true; }
	m_error.clear();

	if (!isValidName(m_options.name))
	{
		m_error = QString("The name '%1' is not valid. Use 1 to 32 of A-Z, a-z, 0-9, _ and -.")
			.arg(m_options.name);
		return false;
	}

	if (!prepareFolder()) { return false; }
	const auto base = QDir{m_folder}.filePath(m_options.name);

	// The lock tells a live server from files that a crash left behind
	auto lock = std::make_unique<QLockFile>(base + ".lock");
	lock->setStaleLockTime(0);
	if (!lock->tryLock(0))
	{
		m_error = lock->error() == QLockFile::LockFailedError
			? QString("The name '%1' is in use by another LMMS.").arg(m_options.name)
			: QString("Cannot create the lock file %1.").arg(base + ".lock");
		return false;
	}

	// We hold the lock, so the old files are from a crash
	QFile::remove(base + ".json");

#ifdef LMMS_BUILD_WIN32
	const auto address = QString("lmms-%1-%2").arg(m_options.name, QString::fromLatin1(randomHex(16)));
#else
	const auto address = base + ".sock";
	if (QFile::encodeName(address).size() >= static_cast<qsizetype>(sizeof(sockaddr_un::sun_path)))
	{
		m_error = QString("The socket path %1 is too long.").arg(address);
		return false;
	}
#endif
	QLocalServer::removeServer(address);

	m_server = new QLocalServer(this);
	m_server->setSocketOptions(QLocalServer::UserAccessOption);
	m_server->setMaxPendingConnections(MaxClients + 1);
	if (!m_server->listen(address))
	{
		m_error = QString("Cannot listen on %1: %2").arg(address, m_server->errorString());
		delete m_server;
		m_server = nullptr;
		return false;
	}
	connect(m_server, &QLocalServer::newConnection, this, &ControlServer::acceptConnections);

	m_lock = std::move(lock);
	m_token = randomHex(32);
	if (!writeConnectionFile())
	{
		close();
		m_error = QString("Cannot write the connection file %1.").arg(connectionFilePath());
		return false;
	}
	return true;
}

void ControlServer::close()
{
	while (!m_connections.empty())
	{
		auto* socket = m_connections.back()->socket;
		m_connections.pop_back();
		socket->disconnect(this);
		socket->abort();
		socket->deleteLater();
	}
	if (m_server)
	{
		m_server->close();
		delete m_server;
		m_server = nullptr;
	}
	removeFiles();
	if (m_lock)
	{
		m_lock->unlock();
		m_lock.reset();
	}
	m_token.clear();
}

bool ControlServer::isListening() const
{
	return m_server && m_server->isListening();
}

QString ControlServer::socketAddress() const
{
	return m_server ? m_server->fullServerName() : QString{};
}

QString ControlServer::connectionFilePath() const
{
	return QDir{m_folder}.filePath(m_options.name + ".json");
}

QString ControlServer::defaultRuntimeFolder()
{
#if defined(LMMS_BUILD_WIN32)
	const auto appData = qEnvironmentVariable("LOCALAPPDATA");
	return appData.isEmpty() ? QString{} : QDir::fromNativeSeparators(appData) + "/LMMS/run";
#elif defined(LMMS_BUILD_APPLE)
	return QDir::tempPath() + "/lmms";
#else
	const auto runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
	if (!runtime.isEmpty()) { return runtime + "/lmms"; }
	return QDir::tempPath() + QString("/lmms-%1").arg(geteuid());
#endif
}

bool ControlServer::isValidName(const QString& name)
{
	if (name.isEmpty() || name.size() > 32) { return false; }
	for (const auto c : name)
	{
		const auto ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
			|| c == '_' || c == '-';
		if (!ok) { return false; }
	}
	return true;
}

bool ControlServer::prepareFolder()
{
	if (m_folder.isEmpty())
	{
		m_error = "No folder for the control socket files.";
		return false;
	}

#ifdef LMMS_BUILD_WIN32
	if (!QDir{}.mkpath(m_folder))
	{
		m_error = QString("Cannot create the folder %1.").arg(m_folder);
		return false;
	}
#else
	const auto path = QFile::encodeName(m_folder);
	struct stat info{};
	if (::lstat(path.constData(), &info) != 0)
	{
		QDir{}.mkpath(QFileInfo{m_folder}.absolutePath());
		if (::mkdir(path.constData(), 0700) != 0 || ::lstat(path.constData(), &info) != 0)
		{
			m_error = QString("Cannot create the folder %1.").arg(m_folder);
			return false;
		}
		// The umask can take bits away from the mode of mkdir
		::chmod(path.constData(), 0700);
		::lstat(path.constData(), &info);
	}

	// The folder, not the socket, keeps other users out (macOS ignores the
	// permissions of a socket file). So the folder must be exactly right.
	if (S_ISLNK(info.st_mode))
	{
		m_error = QString("The folder %1 is a symbolic link.").arg(m_folder);
		return false;
	}
	if (!S_ISDIR(info.st_mode))
	{
		m_error = QString("%1 is not a folder.").arg(m_folder);
		return false;
	}
	if (info.st_uid != ::geteuid())
	{
		m_error = QString("The folder %1 has another owner.").arg(m_folder);
		return false;
	}
	if ((info.st_mode & 07777) != 0700)
	{
		m_error = QString("The folder %1 has mode %2, not 0700.")
			.arg(m_folder).arg(info.st_mode & 07777, 4, 8, QChar('0'));
		return false;
	}
#endif
	return true;
}

bool ControlServer::writeConnectionFile()
{
	const auto content = QJsonObject{
		{"socket", socketAddress()},
		{"token", QString::fromLatin1(m_token)},
		{"pid", QCoreApplication::applicationPid()},
		{"protocol", Protocol},
		{"lmms", QStringLiteral(LMMS_VERSION)},
	};

	// QSaveFile writes a temporary file and then renames it into place
	auto file = QSaveFile{connectionFilePath()};
	if (!file.open(QIODevice::WriteOnly)) { return false; }
	if (!file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) { return false; }
	file.write(QJsonDocument{content}.toJson(QJsonDocument::Compact));
	file.write("\n");
	return file.commit();
}

void ControlServer::removeFiles()
{
	if (m_lock) { QFile::remove(connectionFilePath()); }
}

void ControlServer::acceptConnections()
{
	while (m_server && m_server->hasPendingConnections())
	{
		auto* socket = m_server->nextPendingConnection();
		if (static_cast<int>(m_connections.size()) >= MaxClients)
		{
			socket->write(QJsonDocument{errorMessage(QJsonValue::Null, TooManyConnections,
				QString("Too many connections. The limit is %1.").arg(MaxClients))}.toJson(QJsonDocument::Compact));
			socket->write("\n");
			connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
			socket->disconnectFromServer();
			continue;
		}

		auto connection = std::make_unique<Connection>();
		auto* c = connection.get();
		c->socket = socket;
		c->helloTimer = new QTimer(socket);
		c->helloTimer->setSingleShot(true);
		connect(c->helloTimer, &QTimer::timeout, this, [this, socket] {
			if (auto* connection = findConnection(socket); connection && !connection->authenticated)
			{
				dropConnection(connection);
			}
		});
		c->helloTimer->start(m_options.helloTimeLimit);

		connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
			if (auto* connection = findConnection(socket)) { readFrom(connection); }
		});
		connect(socket, &QLocalSocket::disconnected, this, [this, socket] {
			if (auto* connection = findConnection(socket)) { dropConnection(connection); }
		});
		m_connections.push_back(std::move(connection));
	}
}

ControlServer::Connection* ControlServer::findConnection(QLocalSocket* socket) const
{
	for (const auto& connection : m_connections)
	{
		if (connection->socket == socket) { return connection.get(); }
	}
	return nullptr;
}

void ControlServer::dropConnection(Connection* connection)
{
	const auto it = std::find_if(m_connections.begin(), m_connections.end(),
		[connection](const auto& c) { return c.get() == connection; });
	if (it == m_connections.end()) { return; }

	auto* socket = connection->socket;
	m_connections.erase(it);
	socket->disconnect(this);
	if (socket->state() != QLocalSocket::UnconnectedState)
	{
		// Sends the replies that are still in the buffer, then closes
		connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
		socket->disconnectFromServer();
	}
	else
	{
		socket->deleteLater();
	}
}

void ControlServer::readFrom(Connection* connection)
{
	auto* socket = connection->socket;
	connection->buffer += socket->readAll();
	if (connection->reading) { return; }
	connection->reading = true;

	while (true)
	{
		// handleLine() can run the event loop, and the client can disconnect
		connection = findConnection(socket);
		if (!connection || connection->closing) { return; }

		const auto end = connection->buffer.indexOf('\n');
		const auto length = end < 0 ? connection->buffer.size() : end;
		if (length > MaxLineLength)
		{
			send(connection, errorMessage(QJsonValue::Null, ControlError::InvalidRequest,
				QString("The line is longer than %1 bytes.").arg(MaxLineLength)));
			dropConnection(connection);
			return;
		}
		if (end < 0) { break; }

		auto line = connection->buffer.left(end);
		connection->buffer.remove(0, end + 1);
		if (line.endsWith('\r')) { line.chop(1); }
		if (line.trimmed().isEmpty()) { continue; }
		handleLine(connection, line);
	}
	connection->reading = false;
}

void ControlServer::handleLine(Connection* connection, const QByteArray& line)
{
	auto parseError = QJsonParseError{};
	const auto document = QJsonDocument::fromJson(line, &parseError);
	if (parseError.error != QJsonParseError::NoError)
	{
		// QJsonDocument does not take a bare value such as 42 at the top level,
		// but it is valid JSON. So it is an invalid request, not a parse error.
		auto wrappedError = QJsonParseError{};
		const auto wrapped = QJsonDocument::fromJson("[" + line + "]", &wrappedError);
		if (wrappedError.error == QJsonParseError::NoError && wrapped.array().size() == 1)
		{
			send(connection, errorMessage(QJsonValue::Null, ControlError::InvalidRequest,
				"The request must be one JSON object."));
			return;
		}
		send(connection, errorMessage(QJsonValue::Null, ControlError::ParseError,
			QString("The line is not valid JSON: %1.").arg(parseError.errorString())));
		return;
	}
	if (!document.isObject())
	{
		send(connection, errorMessage(QJsonValue::Null, ControlError::InvalidRequest,
			"The request must be one JSON object. Batches are not supported."));
		return;
	}

	const auto request = document.object();
	if (!request.contains("id")) { return; } // A notification gets no reply

	const auto id = request["id"];
	if (!id.isString() && !id.isDouble())
	{
		send(connection, errorMessage(QJsonValue::Null, ControlError::InvalidRequest,
			"The id must be a string or a number."));
		return;
	}
	if (request["jsonrpc"] != QJsonValue{"2.0"})
	{
		send(connection, errorMessage(id, ControlError::InvalidRequest, "The jsonrpc member must be \"2.0\"."));
		return;
	}
	if (!request["method"].isString())
	{
		send(connection, errorMessage(id, ControlError::InvalidRequest, "The method must be a string."));
		return;
	}
	const auto params = request["params"];
	if (!params.isUndefined() && !params.isObject())
	{
		send(connection, errorMessage(id, ControlError::InvalidParams,
			"The params must be an object with named parameters."));
		return;
	}

	const auto method = request["method"].toString();
	if (method == "ping")
	{
		send(connection, resultMessage(id, {}));
		return;
	}
	if (method == "hello")
	{
		if (connection->authenticated)
		{
			send(connection, errorMessage(id, ControlError::InvalidRequest, "The connection already sent hello."));
			return;
		}
		send(connection, hello(connection, id, params.toObject()));
		if (connection->closing) { dropConnection(connection); }
		return;
	}
	if (!connection->authenticated)
	{
		send(connection, errorMessage(id, NotAuthenticated, "Send hello with the token first."));
		return;
	}
	if (m_inRequest || isBusy())
	{
		send(connection, errorMessage(id, ControlError::Busy, "LMMS is busy. Try again soon.",
			{{"retry", true}}));
		return;
	}

	// The method can run the event loop, and the client can disconnect then.
	// The connection is deleted, the reply is discarded and the edit stays.
	auto* socket = connection->socket;
	m_inRequest = true;
	const auto reply = m_api->call(method, params.toObject());
	m_inRequest = false;
	connection = findConnection(socket);
	if (!connection) { return; }
	send(connection, reply.ok
		? resultMessage(id, reply.result)
		: errorMessage(id, reply.error.code, reply.error.message, reply.error.data));
}

QJsonObject ControlServer::hello(Connection* connection, const QJsonValue& id, const QJsonObject& params)
{
	for (auto it = params.begin(); it != params.end(); ++it)
	{
		if (it.key() != "token" && it.key() != "protocol" && it.key() != "client")
		{
			return errorMessage(id, ControlError::InvalidParams,
				QString("Unknown parameter '%1'.").arg(it.key()), {{"param", it.key()}});
		}
	}

	const auto token = params["token"];
	if (!token.isString() || !equalInConstantTime(token.toString().toLatin1(), m_token))
	{
		connection->closing = true;
		return errorMessage(id, InvalidToken, "The token is not correct. Read it from the connection file.");
	}

	const auto protocol = params["protocol"];
	if (!protocol.isDouble())
	{
		return errorMessage(id, ControlError::InvalidParams, "The protocol must be a whole number.",
			{{"param", "protocol"}});
	}
	if (protocol.toDouble() != Protocol)
	{
		connection->closing = true;
		return errorMessage(id, UnsupportedProtocol,
			QString("Protocol %1 is not supported.").arg(protocol.toDouble()),
			{{"supported", QJsonArray{Protocol}}});
	}

	connection->authenticated = true;
	connection->helloTimer->stop();
	const auto client = params["client"].toString();
	qInfo("Control socket: client connected%s", client.isEmpty() ? "" : qPrintable(": " + client));

	auto methods = QJsonArray{"hello", "ping"};
	for (const auto& name : ControlApi::methods()) { methods.append(name); }
	return resultMessage(id, {
		{"protocol", Protocol},
		{"lmms", QStringLiteral(LMMS_VERSION)},
		{"gen", m_api->gen()},
		{"methods", methods},
	});
}

void ControlServer::send(Connection* connection, const QJsonObject& message)
{
	connection->socket->write(QJsonDocument{message}.toJson(QJsonDocument::Compact));
	connection->socket->write("\n");
}

bool ControlServer::isBusy() const
{
	if (m_options.busy) { return m_options.busy(); }
	if (Engine::getSong()->isLoadingProject()) { return true; }
	return qobject_cast<QApplication*>(QCoreApplication::instance()) && QApplication::activeModalWidget();
}

} // namespace lmms
