/*
 * RelativePathsTest.cpp
 *
 * Copyright (c) 2017 Tres Finocchiaro <tres/dot/finocchiaro/at/gmail.com>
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

#include <QObject>
#include <QtTest>

#include "ConfigManager.h"
#include "PathUtil.h"

class RelativePathsTest : public QObject
{
	Q_OBJECT
private slots:
	void PathUtilComparisonTests()
	{
		using namespace lmms;

		QFileInfo fi(ConfigManager::inst()->factorySamplesDir() + "/drums/kick01.ogg");
		QVERIFY(fi.exists());

		QString absPath = fi.absoluteFilePath();
		QString oldRelPath = "drums/kick01.ogg";
		QString relPath = PathUtil::basePrefix(PathUtil::Base::FactorySample) + "drums/kick01.ogg";
		QString fuzPath = absPath;
		fuzPath.replace(relPath, "drums/.///kick01.ogg");

		//Test nicely formatted paths
		QCOMPARE(PathUtil::toShortestRelative(absPath), relPath);
		QCOMPARE(PathUtil::toAbsolute(relPath), absPath);

		//Test upgrading old paths
		QCOMPARE(PathUtil::toShortestRelative(oldRelPath), relPath);
		QCOMPARE(PathUtil::toAbsolute(oldRelPath), absPath);

		//Test weird but valid paths
		QCOMPARE(PathUtil::toShortestRelative(fuzPath), relPath);
		QCOMPARE(PathUtil::toAbsolute(fuzPath), absPath);

		//Empty paths should stay empty
		QString empty = QString("");
		QCOMPARE(PathUtil::stripPrefix(""), empty);
		QCOMPARE(PathUtil::cleanName(""), empty);
		QCOMPARE(PathUtil::toAbsolute(""), empty);
		QCOMPARE(PathUtil::toShortestRelative(""), empty);
	}

	//! Test that repeated VST folders are removed and the first of each is kept
	void UniqueDirsTest()
	{
		using namespace lmms;

		QTemporaryDir root;
		QVERIFY(root.isValid());
		const QString a = root.path() + "/a";
		const QString b = root.path() + "/b";
		QVERIFY(QDir().mkpath(a));
		QVERIFY(QDir().mkpath(b));

		const QStringList dirs = PathUtil::uniqueDirs(
			{b + "/", a, b, a + "/./", root.path() + "/missing"});
		QCOMPARE(dirs, QStringList({b + "/", a + "/", root.path() + "/missing/"}));
	}

	//! Test that a link to a VST folder counts as that folder
	void UniqueDirsLinkTest()
	{
		using namespace lmms;

#ifdef Q_OS_WIN
		QSKIP("On Windows, QFile::link makes a .lnk shortcut file, not a link to a folder");
#endif
		QTemporaryDir root;
		QVERIFY(root.isValid());
		const QString a = root.path() + "/a";
		QVERIFY(QDir().mkpath(a));
		QVERIFY(QFile::link(a, root.path() + "/link-to-a"));

		const QStringList dirs = PathUtil::uniqueDirs({a, root.path() + "/link-to-a"});
		QCOMPARE(dirs, QStringList({a + "/"}));
	}

	//! Test that a relative VST path resolves from the first folder that holds it
	void FindInDirsTest()
	{
		using namespace lmms;

		QTemporaryDir root;
		QVERIFY(root.isValid());
		const QString first = root.path() + "/first/";
		const QString second = root.path() + "/second/";
		const QString third = root.path() + "/third/";
		QVERIFY(QDir().mkpath(second + "Both.vst"));
		QVERIFY(QDir().mkpath(third + "Both.vst"));
		QVERIFY(QDir().mkpath(third + "sub/Deep.vst"));
		const QStringList dirs = {first, second, third};

		QCOMPARE(PathUtil::findInDirs(dirs, "Both.vst"), second + "Both.vst");
		QCOMPARE(PathUtil::findInDirs(dirs, "sub/Deep.vst"), third + "sub/Deep.vst");
		// When no folder holds the path, use the first folder
		QCOMPARE(PathUtil::findInDirs(dirs, "Missing.vst"), first + "Missing.vst");
	}

	//! Test that a VST path is made relative only when it resolves back to the same plugin
	void RelativeToDirsTest()
	{
		using namespace lmms;

		QTemporaryDir root;
		QVERIFY(root.isValid());
		const QString first = root.path() + "/first/";
		const QString second = root.path() + "/second/";
		QVERIFY(QDir().mkpath(first + "Both.vst"));
		QVERIFY(QDir().mkpath(second + "Both.vst"));
		QVERIFY(QDir().mkpath(second + "sub/Only.vst"));
		const QStringList dirs = {first, second};

		QCOMPARE(PathUtil::relativeToDirs(dirs, first + "Both.vst"), QString("Both.vst"));
		QCOMPARE(PathUtil::relativeToDirs(dirs, second + "sub/Only.vst"), QString("sub/Only.vst"));
		// The first folder holds the same relative path, so a relative path would load the wrong plugin
		QCOMPARE(PathUtil::relativeToDirs(dirs, second + "Both.vst"), QString());
		// A missing plugin in a later folder would resolve to the first folder
		QCOMPARE(PathUtil::relativeToDirs(dirs, second + "Missing.vst"), QString());
		// A missing plugin in the first folder stays relative, as before
		QCOMPARE(PathUtil::relativeToDirs(dirs, first + "Missing.vst"), QString("Missing.vst"));
		QCOMPARE(PathUtil::relativeToDirs(dirs, root.path() + "/Outside.vst"), QString());
	}

	//! Test that VST paths save relative to, and load from, the VST folder setting
	void UserVstPathTest()
	{
		using namespace lmms;

		QTemporaryDir root;
		QVERIFY(root.isValid());
		const QString vstDir = root.path() + "/vst/";
		QVERIFY(QDir().mkpath(vstDir + "LmmsTestPlugin.vst"));

		const QString oldVstDir = ConfigManager::inst()->vstDir();
		ConfigManager::inst()->setVSTDir(vstDir);

		QCOMPARE(PathUtil::vstDirs().first(), vstDir);
		QCOMPARE(PathUtil::toShortestRelative(vstDir + "LmmsTestPlugin.vst"), QString("uservst:LmmsTestPlugin.vst"));
		QCOMPARE(PathUtil::toAbsolute("uservst:LmmsTestPlugin.vst"), vstDir + "LmmsTestPlugin.vst");
		// VstEffect saves a bare relative path
		QCOMPARE(PathUtil::toAbsolute("LmmsTestPlugin.vst"), vstDir + "LmmsTestPlugin.vst");

#ifdef LMMS_BUILD_APPLE
		const QString userDir = QDir::homePath() + "/Library/Audio/Plug-Ins/VST/";
		QCOMPARE(PathUtil::vstDirs(), QStringList({vstDir, userDir, "/Library/Audio/Plug-Ins/VST/"}));
		ConfigManager::inst()->setVSTDir(userDir);
		QCOMPARE(PathUtil::vstDirs(), QStringList({userDir, "/Library/Audio/Plug-Ins/VST/"}));
#else
		QCOMPARE(PathUtil::vstDirs(), QStringList({vstDir}));
#endif

		ConfigManager::inst()->setVSTDir(oldVstDir);
	}

	//! Test UTF-8 encoded std::string --> std::filesystem:path conversion
	void StringToPathTest()
	{
		using namespace lmms;

		const auto qPath = ConfigManager::inst()->factorySamplesDir() + QString::fromUtf16(u"/fake/音楽.wav");
		const std::filesystem::path expected = qPath.toStdU16String();

		const std::filesystem::path actual = PathUtil::stringToPath(qPath.toStdString());

		const auto actualComparable = QString::fromStdU16String(actual.u16string());
		const auto expectedComparable = QString::fromStdU16String(expected.u16string());
		QCOMPARE(actualComparable, expectedComparable);
	}

	//! Test QString --> std::filesystem:path conversion
	void QStringToPathTest()
	{
		using namespace lmms;

		const auto qPath = ConfigManager::inst()->factorySamplesDir() + QString::fromUtf16(u"/fake/音楽.wav");
		const std::filesystem::path expected = qPath.toStdU16String();

		const std::filesystem::path actual = PathUtil::stringToPath(qPath);

		const auto actualComparable = QString::fromStdU16String(actual.u16string());
		const auto expectedComparable = QString::fromStdU16String(expected.u16string());
		QCOMPARE(actualComparable, expectedComparable);
	}

	//! Test std::filesystem:path --> UTF-8 encoded std::string conversion
	void PathToStringTest()
	{
		using namespace lmms;

		const auto expected = ConfigManager::inst()->factorySamplesDir() + QString::fromUtf16(u"/fake/音楽.wav");
		const std::filesystem::path filePath = expected.toStdU16String();

		const std::string actual = PathUtil::pathToString(filePath);

		const auto actualComparable = QString::fromStdString(actual);
		QCOMPARE(actualComparable, expected);
	}
};

QTEST_GUILESS_MAIN(RelativePathsTest)
#include "RelativePathsTest.moc"
