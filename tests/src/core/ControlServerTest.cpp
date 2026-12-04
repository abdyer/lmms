/*
 * ControlServerTest.cpp - round-trip tests for the local control socket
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

#include <memory>
#include <vector>

#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QProcess>
#include <QRegularExpression>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QtTest>

#include "ControlApi.h"
#include "ControlServer.h"
#include "Engine.h"
#include "lmmsconfig.h"
#include "Song.h"
#include "Track.h"

#ifndef LMMS_BUILD_WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace lmms;

namespace
{

//! Runs the event loop until the condition is true or the time is over.
//! The server is in this thread, so the client must not block.
template<typename Condition>
bool waitFor(Condition condition, int ms = 3000)
{
	const auto deadline = QDeadlineTimer{ms};
	while (!condition())
	{
		if (deadline.hasExpired()) { return false; }
		QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
		QTest::qWait(1);
	}
	return true;
}

//! A test client on a QLocalSocket in this process
class Client
{
public:
	explicit Client(const QString& address)
	{
		m_socket.connectToServer(address);
		m_connected = waitFor([&] { return m_socket.state() == QLocalSocket::ConnectedState; });
	}

	bool isConnected() const { return m_connected; }

	void writeRaw(const QByteArray& data)
	{
		m_socket.write(data);
		m_socket.flush();
	}

	void send(const QJsonObject& message)
	{
		writeRaw(QJsonDocument{message}.toJson(QJsonDocument::Compact) + '\n');
	}

	//! Waits for one reply line. Gives an empty object if none came.
	QJsonObject read(int ms = 3000)
	{
		if (!waitFor([&] { return m_socket.canReadLine(); }, ms)) { return {}; }
		return QJsonDocument::fromJson(m_socket.readLine()).object();
	}

	bool hasLine(int ms = 200)
	{
		return waitFor([&] { return m_socket.canReadLine(); }, ms);
	}

	//! Sends a request and waits for its reply
	QJsonObject call(const QString& method, const QJsonObject& params = {}, const QJsonValue& id = 1)
	{
		send({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}});
		return read();
	}

	bool waitClosed(int ms = 3000)
	{
		return waitFor([&] { return m_socket.state() == QLocalSocket::UnconnectedState; }, ms);
	}

private:
	QLocalSocket m_socket;
	bool m_connected = false;
};

QJsonObject readJsonFile(const QString& path)
{
	auto file = QFile{path};
	if (!file.open(QIODevice::ReadOnly)) { return {}; }
	return QJsonDocument::fromJson(file.readAll()).object();
}

} // namespace

class ControlServerTest : public QObject
{
	Q_OBJECT
private:
	std::unique_ptr<QTemporaryDir> m_tmp;

	QString folder() const { return m_tmp->path() + "/run"; }

	ControlServer::Options options(const QString& name = "test") const
	{
		auto o = ControlServer::Options{};
		o.name = name;
		o.runtimeFolder = folder();
		o.helloTimeLimit = 2000;
		return o;
	}

	//! Makes a server that listens
	std::unique_ptr<ControlServer> startServer(ControlServer::Options o)
	{
		auto server = std::make_unique<ControlServer>(std::move(o));
		const auto ok = server->listen();
		if (!ok) { qWarning() << "listen failed:" << server->errorString(); }
		[&] { QVERIFY(ok); }();
		return server;
	}

	std::unique_ptr<ControlServer> startServer() { return startServer(options()); }

	static QString token(const ControlServer& server)
	{
		return readJsonFile(server.connectionFilePath())["token"].toString();
	}

	static QJsonObject helloParams(const ControlServer& server)
	{
		return {{"token", token(server)}, {"protocol", 1}, {"client", "ControlServerTest"}};
	}

	//! A client that has sent a correct hello
	std::unique_ptr<Client> connectClient(const ControlServer& server)
	{
		auto client = std::make_unique<Client>(server.socketAddress());
		const auto reply = client->call("hello", helloParams(server));
		[&] { QVERIFY2(reply.contains("result"), qPrintable(QJsonDocument{reply}.toJson())); }();
		return client;
	}

	static int errorCode(const QJsonObject& reply)
	{
		return reply["error"].toObject()["code"].toInt();
	}

private slots:
	void initTestCase()
	{
		Engine::init(true);
	}

	void cleanupTestCase()
	{
		Engine::destroy();
	}

	void init()
	{
#ifdef LMMS_BUILD_WIN32
		m_tmp = std::make_unique<QTemporaryDir>();
#else
		// A short folder, so that the socket path is under the sun_path limit
		m_tmp = std::make_unique<QTemporaryDir>("/tmp/lmms-test-XXXXXX");
#endif
		QVERIFY(m_tmp->isValid());
	}

	void cleanup()
	{
		m_tmp.reset();
	}

	void listenWritesTheConnectionFile()
	{
		auto server = startServer();
		QVERIFY(server->isListening());
		QCOMPARE(server->connectionFilePath(), folder() + "/test.json");

		const auto file = readJsonFile(server->connectionFilePath());
		QCOMPARE(file["socket"].toString(), server->socketAddress());
		QCOMPARE(qint64(file["pid"].toDouble()), QCoreApplication::applicationPid());
		QCOMPARE(file["protocol"].toInt(), 1);
		QVERIFY(!file["lmms"].toString().isEmpty());
		QVERIFY(QRegularExpression{"^[0-9a-f]{64}$"}.match(file["token"].toString()).hasMatch());
#ifdef LMMS_BUILD_WIN32
		QVERIFY(QRegularExpression{"^\\\\\\\\\\.\\\\pipe\\\\lmms-test-[0-9a-f]{32}$"}
			.match(server->socketAddress()).hasMatch());
#else
		QCOMPARE(server->socketAddress(), folder() + "/test.sock");
		QVERIFY(QFileInfo::exists(server->socketAddress()));
#endif
	}

	void tokenIsNewAtEachStart()
	{
		auto first = startServer();
		const auto firstToken = token(*first);
		const auto firstAddress = first->socketAddress();
		first->close();

		auto second = startServer();
		QVERIFY(!firstToken.isEmpty());
		QVERIFY(token(*second) != firstToken);
#ifdef LMMS_BUILD_WIN32
		// The pipe name has a new random part at each start
		QVERIFY(second->socketAddress() != firstAddress);
#endif
	}

	void closeRemovesTheFilesAndReleasesTheLock()
	{
		auto server = startServer();
		const auto address = server->socketAddress();
		server->close();

		QVERIFY(!server->isListening());
		QVERIFY(!QFileInfo::exists(folder() + "/test.json"));
#ifndef LMMS_BUILD_WIN32
		QVERIFY(!QFileInfo::exists(address));
#endif
		// The lock is free, so a new server can start on the name
		auto next = startServer();
		QVERIFY(next->isListening());
	}

	void nameInUseIsRefused()
	{
		auto first = startServer();
		const auto firstToken = token(*first);

		auto second = ControlServer{options()};
		QVERIFY(!second.listen());
		QVERIFY(second.errorString().contains("in use"));

		// The first server continues, with its files
		QVERIFY(first->isListening());
		QCOMPARE(token(*first), firstToken);
		auto client = Client{first->socketAddress()};
		QVERIFY(client.isConnected());
	}

	void staleFilesAreRemoved()
	{
		// Files that a crash left behind, with no lock holder
		QVERIFY(QDir{}.mkpath(folder()));
#ifndef LMMS_BUILD_WIN32
		QVERIFY(QFile::setPermissions(folder(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
		auto socketFile = QFile{folder() + "/test.sock"};
		QVERIFY(socketFile.open(QIODevice::WriteOnly));
		socketFile.close();
#endif
		auto jsonFile = QFile{folder() + "/test.json"};
		QVERIFY(jsonFile.open(QIODevice::WriteOnly));
		jsonFile.write("{\"token\": \"old\"}\n");
		jsonFile.close();

		// A lock file of a process that does not run now, as a crash leaves it
		auto process = QProcess{};
#ifdef LMMS_BUILD_WIN32
		process.start("cmd", QStringList{"/c", "exit"});
#else
		process.start("true", QStringList{});
#endif
		QVERIFY(process.waitForStarted());
		const auto deadPid = process.processId();
		QVERIFY(process.waitForFinished());
		auto lockFile = QFile{folder() + "/test.lock"};
		QVERIFY(lockFile.open(QIODevice::WriteOnly));
		lockFile.write(QString("%1\nlmms\n%2\n").arg(deadPid).arg(QSysInfo::machineHostName()).toUtf8());
		lockFile.close();

		auto server = startServer();
		QVERIFY(server->isListening());
		QVERIFY(token(*server) != "old");
		auto client = Client{server->socketAddress()};
		QVERIFY(client.isConnected());
	}

	void badNamesAreRefused_data()
	{
		QTest::addColumn<QString>("name");
		QTest::newRow("empty") << "";
		QTest::newRow("slash") << "a/b";
		QTest::newRow("dot") << "a.b";
		QTest::newRow("space") << "a b";
		QTest::newRow("33 characters") << QString(33, 'a');
	}

	void badNamesAreRefused()
	{
		QFETCH(QString, name);
		auto server = ControlServer{options(name)};
		QVERIFY(!server.listen());
		QVERIFY(server.errorString().contains("name"));
	}

	void goodNamesAreAccepted()
	{
		auto server = startServer(options("Abc_09-" + QString(25, 'z')));
		QVERIFY(server->isListening());
	}

	void pingWorksBeforeHello()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		const auto reply = client.call("ping", {}, "p1");
		QCOMPARE(reply["jsonrpc"].toString(), "2.0");
		QCOMPARE(reply["id"].toString(), "p1");
		QCOMPARE(reply["result"].toObject(), QJsonObject{});
	}

	void otherMethodsNeedHello()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		const auto reply = client.call("get_project_summary", {}, 7);
		QCOMPARE(reply["id"].toInt(), 7);
		QCOMPARE(errorCode(reply), -32002);
		// The connection stays open
		QCOMPARE(client.call("ping")["result"].toObject(), QJsonObject{});
	}

	void helloGivesTheServerInfo()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		const auto result = client.call("hello", helloParams(*server))["result"].toObject();
		QCOMPARE(result["protocol"].toInt(), 1);
		QVERIFY(!result["lmms"].toString().isEmpty());
		QCOMPARE(result["gen"].toString(), server->api().gen());
		const auto methods = result["methods"].toArray().toVariantList();
		QVERIFY(methods.contains("ping"));
		QVERIFY(methods.contains("get_project_summary"));
		QVERIFY(methods.contains("set_notes"));
	}

	void badTokenClosesTheConnection_data()
	{
		QTest::addColumn<QJsonValue>("token");
		QTest::newRow("wrong") << QJsonValue{QString(64, 'a')};
		QTest::newRow("missing") << QJsonValue{QJsonValue::Undefined};
		QTest::newRow("not a string") << QJsonValue{5};
	}

	void badTokenClosesTheConnection()
	{
		QFETCH(QJsonValue, token);
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		auto params = QJsonObject{{"protocol", 1}};
		if (!token.isUndefined()) { params["token"] = token; }
		QCOMPARE(errorCode(client.call("hello", params)), -32003);
		QVERIFY(client.waitClosed());
	}

	void unsupportedProtocolClosesTheConnection()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		auto params = helloParams(*server);
		params["protocol"] = 2;
		const auto error = client.call("hello", params)["error"].toObject();
		QCOMPARE(error["code"].toInt(), -32004);
		QCOMPARE(error["data"].toObject()["supported"].toArray(), QJsonArray{1});
		QVERIFY(client.waitClosed());
	}

	void secondHelloIsInvalid()
	{
		auto server = startServer();
		auto client = connectClient(*server);
		QCOMPARE(errorCode(client->call("hello", helloParams(*server))), -32600);
		QCOMPARE(client->call("ping")["result"].toObject(), QJsonObject{});
	}

	void noHelloInTimeClosesTheConnection()
	{
		auto o = options();
		o.helloTimeLimit = 200;
		auto server = startServer(o);
		auto client = Client{server->socketAddress()};
		QVERIFY(client.isConnected());
		QVERIFY(client.waitClosed(2000));
	}

	void helloInTimeKeepsTheConnection()
	{
		auto o = options();
		o.helloTimeLimit = 200;
		auto server = startServer(o);
		auto client = connectClient(*server);
		QTest::qWait(400);
		QCOMPARE(client->call("ping")["result"].toObject(), QJsonObject{});
	}

	void methodRunsEndToEnd()
	{
		auto server = startServer();
		auto client = connectClient(*server);
		const auto result = client->call("get_project_summary")["result"].toObject();
		QCOMPARE(result["gen"].toString(), server->api().gen());
		QVERIFY(result.contains("tempo"));
	}

	void lineInTwoWrites()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		client.writeRaw("{\"jsonrpc\": \"2.0\", \"id\": 1, ");
		QVERIFY(!client.hasLine());
		client.writeRaw("\"method\": \"ping\"}\n");
		QCOMPARE(client.read()["id"].toInt(), 1);
	}

	void twoRequestsInOneWrite()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		client.writeRaw("{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": \"ping\"}\n"
			"{\"jsonrpc\": \"2.0\", \"id\": 2, \"method\": \"ping\"}\n");
		QCOMPARE(client.read()["id"].toInt(), 1);
		QCOMPARE(client.read()["id"].toInt(), 2);
	}

	void carriageReturnBeforeTheNewlineIsIgnored()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		client.writeRaw("{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": \"ping\"}\r\n");
		QCOMPARE(client.read()["result"].toObject(), QJsonObject{});
	}

	void blankLinesAreIgnored()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		client.writeRaw("\n\r\n  \n{\"jsonrpc\": \"2.0\", \"id\": 3, \"method\": \"ping\"}\n");
		QCOMPARE(client.read()["id"].toInt(), 3);
		QVERIFY(!client.hasLine());
	}

	void lineOverTheLimitClosesTheConnection()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		client.writeRaw(QByteArray(ControlServer::MaxLineLength + 1, 'x'));
		const auto reply = client.read();
		QCOMPARE(errorCode(reply), -32600);
		QVERIFY(reply["id"].isNull());
		QVERIFY(client.waitClosed());
	}

	void lineAtTheLimitIsAccepted()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		const auto request = QByteArray{"{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": \"ping\"}"};
		const auto padding = QByteArray(ControlServer::MaxLineLength - request.size(), ' ');
		client.writeRaw(padding + request + '\n');
		QCOMPARE(client.read()["id"].toInt(), 1);
	}

	void notJsonKeepsTheConnection()
	{
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		client.writeRaw("this is not json\n");
		const auto reply = client.read();
		QCOMPARE(errorCode(reply), -32700);
		QVERIFY(reply["id"].isNull());
		QCOMPARE(client.call("ping")["result"].toObject(), QJsonObject{});
	}

	void invalidRequests_data()
	{
		QTest::addColumn<QByteArray>("line");
		QTest::addColumn<int>("code");
		QTest::addColumn<QJsonValue>("id");
		QTest::newRow("batch") << QByteArray{"[{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": \"ping\"}]"}
			<< -32600 << QJsonValue{};
		QTest::newRow("not an object") << QByteArray{"42"} << -32600 << QJsonValue{};
		QTest::newRow("two values") << QByteArray{"1, 2"} << -32700 << QJsonValue{};
		QTest::newRow("id null") << QByteArray{"{\"jsonrpc\": \"2.0\", \"id\": null, \"method\": \"ping\"}"}
			<< -32600 << QJsonValue{};
		QTest::newRow("id object") << QByteArray{"{\"jsonrpc\": \"2.0\", \"id\": {}, \"method\": \"ping\"}"}
			<< -32600 << QJsonValue{};
		QTest::newRow("no jsonrpc") << QByteArray{"{\"id\": 4, \"method\": \"ping\"}"}
			<< -32600 << QJsonValue{4};
		QTest::newRow("no method") << QByteArray{"{\"jsonrpc\": \"2.0\", \"id\": 4}"}
			<< -32600 << QJsonValue{4};
		QTest::newRow("params array") << QByteArray{"{\"jsonrpc\": \"2.0\", \"id\": 4, \"method\": \"ping\", \"params\": []}"}
			<< -32602 << QJsonValue{4};
	}

	void invalidRequests()
	{
		QFETCH(QByteArray, line);
		QFETCH(int, code);
		QFETCH(QJsonValue, id);
		auto server = startServer();
		auto client = Client{server->socketAddress()};
		client.writeRaw(line + '\n');
		const auto reply = client.read();
		QCOMPARE(errorCode(reply), code);
		QCOMPARE(reply["id"], id);
	}

	void notificationGetsNoReply()
	{
		auto server = startServer();
		auto client = connectClient(*server);
		client->send({{"jsonrpc", "2.0"}, {"method", "get_project_summary"}});
		QCOMPARE(client->call("ping", {}, 9)["id"].toInt(), 9);
		QVERIFY(!client->hasLine());
	}

	void unknownMethod()
	{
		auto server = startServer();
		auto client = connectClient(*server);
		QCOMPARE(errorCode(client->call("no_such_method")), -32601);
	}

	void unknownParam()
	{
		auto server = startServer();
		auto client = connectClient(*server);
		QCOMPARE(errorCode(client->call("get_project_summary", {{"x", 1}})), -32602);
		QCOMPARE(errorCode(client->call("hello", {{"x", 1}})), -32600); // already sent hello
		auto other = Client{server->socketAddress()};
		auto params = helloParams(*server);
		params["x"] = 1;
		QCOMPARE(errorCode(other.call("hello", params)), -32602);
	}

	void ninthClientIsRefused()
	{
		auto server = startServer();
		auto clients = std::vector<std::unique_ptr<Client>>{};
		for (auto i = 0; i < ControlServer::MaxClients; ++i) { clients.push_back(connectClient(*server)); }

		auto ninth = Client{server->socketAddress()};
		const auto reply = ninth.read();
		QCOMPARE(errorCode(reply), -32001);
		QVERIFY(ninth.waitClosed());

		// When one client goes, a new one can connect
		clients.pop_back();
		QTest::qWait(100);
		auto next = connectClient(*server);
		QCOMPARE(next->call("ping")["result"].toObject(), QJsonObject{});
	}

	void clientsShareHandles()
	{
		auto server = startServer();
		Track::create(Track::Type::Sample, Engine::getSong())->setName("Drums");
		auto first = connectClient(*server);
		auto second = connectClient(*server);

		const auto tracks = first->call("list_tracks")["result"].toObject()["tracks"].toArray();
		QCOMPARE(tracks.size(), 1);
		const auto handle = tracks[0].toObject()["handle"].toString();
		const auto reply = second->call("list_clips", {{"track", handle}});
		QVERIFY2(reply.contains("result"), qPrintable(QJsonDocument{reply}.toJson()));

		Engine::getSong()->clearProject();
	}

	void busyGivesRetry()
	{
		auto busy = false;
		auto o = options();
		o.busy = [&busy] { return busy; };
		auto server = startServer(o);
		auto client = connectClient(*server);

		busy = true;
		const auto error = client->call("get_project_summary")["error"].toObject();
		QCOMPARE(error["code"].toInt(), -32011);
		QCOMPARE(error["data"].toObject()["retry"].toBool(), true);
		// ping does not touch the project, so it works when LMMS is busy
		QCOMPARE(client->call("ping")["result"].toObject(), QJsonObject{});

		busy = false;
		QVERIFY(client->call("get_project_summary").contains("result"));
	}

#ifndef LMMS_BUILD_WIN32
	void folderIsMadeWithMode0700()
	{
		auto server = startServer();
		struct stat info{};
		QCOMPARE(::lstat(QFile::encodeName(folder()).constData(), &info), 0);
		QCOMPARE(info.st_mode & 07777, mode_t{0700});
		QCOMPARE(::lstat(QFile::encodeName(server->connectionFilePath()).constData(), &info), 0);
		QCOMPARE(info.st_mode & 07777, mode_t{0600});
	}

	void folderWithAnotherModeIsRefused()
	{
		QVERIFY(QDir{}.mkpath(folder()));
		QVERIFY(::chmod(QFile::encodeName(folder()).constData(), 0755) == 0);
		auto server = ControlServer{options()};
		QVERIFY(!server.listen());
		QVERIFY(server.errorString().contains("mode"));
		QVERIFY(!QFileInfo::exists(folder() + "/test.json"));
	}

	void folderThatIsASymlinkIsRefused()
	{
		const auto target = m_tmp->path() + "/target";
		QVERIFY(QDir{}.mkpath(target));
		QVERIFY(::chmod(QFile::encodeName(target).constData(), 0700) == 0);
		QVERIFY(QFile::link(target, folder()));
		auto server = ControlServer{options()};
		QVERIFY(!server.listen());
		QVERIFY(server.errorString().contains("symbolic link"));
		QVERIFY(!QFileInfo::exists(target + "/test.json"));
	}

	void folderOfAnotherOwnerIsRefused()
	{
		// Only root can make a folder that belongs to another user
		if (::geteuid() != 0) { QSKIP("Needs root"); }
		QVERIFY(QDir{}.mkpath(folder()));
		QVERIFY(::chmod(QFile::encodeName(folder()).constData(), 0700) == 0);
		QVERIFY(::chown(QFile::encodeName(folder()).constData(), 1, 1) == 0);
		auto server = ControlServer{options()};
		QVERIFY(!server.listen());
		QVERIFY(server.errorString().contains("owner"));
	}

	void socketPathThatIsTooLongIsRefused()
	{
		auto o = options("x");
		o.runtimeFolder = m_tmp->path() + "/" + QString(120, 'd');
		auto server = ControlServer{o};
		QVERIFY(!server.listen());
		QVERIFY(server.errorString().contains("too long"));
	}
#endif
};

QTEST_GUILESS_MAIN(ControlServerTest)
#include "ControlServerTest.moc"
