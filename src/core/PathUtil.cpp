/*
 * PathUtil.cpp
 *
 * Copyright (c) 2019-2022 Spekular <Spekularr@gmail.com>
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

#include "PathUtil.h"

#include <QDir>
#include <QFileInfo>

#include "ConfigManager.h"
#include "Engine.h"
#include "lmmsconfig.h" // IWYU pragma: keep
#include "IoHelper.h" // IWYU pragma: keep
#include "Song.h"

namespace lmms::PathUtil
{
	auto relativeBases = std::array{ Base::ProjectDir, Base::FactoryProjects, Base::FactorySample, Base::UserSample, Base::UserVST, Base::Preset,
		Base::FactoryPresets, Base::UserLADSPA, Base::DefaultLADSPA, Base::UserSoundfont, Base::DefaultSoundfont, Base::UserGIG, Base::DefaultGIG,
		Base::LocalDir };

	QString baseLocation(const Base base, bool* error /* = nullptr*/)
	{
		// error is false unless something goes wrong
		if (error) { *error = false; }

		QString loc = "";
		switch (base)
		{
			case Base::ProjectDir       : loc = ConfigManager::inst()->userProjectsDir(); break;
			case Base::FactoryProjects :
			{
				QDir fpd = QDir(ConfigManager::inst()->factoryProjectsDir());
				loc = fpd.absolutePath(); break;
			}
			case Base::FactorySample    :
			{
				QDir fsd = QDir(ConfigManager::inst()->factorySamplesDir());
				loc = fsd.absolutePath(); break;
			}
			case Base::UserSample       : loc = ConfigManager::inst()->userSamplesDir(); break;
			case Base::UserVST          : loc = ConfigManager::inst()->userVstDir(); break;
			case Base::Preset           : loc = ConfigManager::inst()->userPresetsDir(); break;
			case Base::FactoryPresets    :
			{
				QDir fpd = QDir(ConfigManager::inst()->factoryPresetsDir());
				loc = fpd.absolutePath(); break;
			}
			case Base::UserLADSPA       : loc = ConfigManager::inst()->ladspaDir(); break;
			case Base::DefaultLADSPA    : loc = ConfigManager::inst()->userLadspaDir(); break;
			case Base::UserSoundfont    : loc = ConfigManager::inst()->sf2Dir(); break;
			case Base::DefaultSoundfont : loc = ConfigManager::inst()->userSf2Dir(); break;
			case Base::UserGIG          : loc = ConfigManager::inst()->gigDir(); break;
			case Base::DefaultGIG       : loc = ConfigManager::inst()->userGigDir(); break;
			case Base::LocalDir:
			{
				const Song* s = Engine::getSong();
				QString projectPath;
				if (s)
				{
					projectPath = s->projectFileName();
					loc = QFileInfo(projectPath).path();
				}
				// We resolved it properly if we had an open Song and the project
				// filename wasn't empty
				if (error) { *error = (!s || projectPath.isEmpty()); }
				break;
			}
			default                   : return QString("");
		}
		return QDir::cleanPath(loc) + "/";
	}

	QDir baseQDir (const Base base, bool* error /* = nullptr*/)
	{
		if (base == Base::Absolute)
		{
			if (error) { *error = false; }
			return QDir::root();
		}
		return QDir(baseLocation(base, error));
	}

	QString basePrefix(const Base base)
	{
		switch (base)
		{
			case Base::ProjectDir       : return QStringLiteral("userprojects:");
			case Base::FactoryProjects  : return QStringLiteral("factoryprojects:");
			case Base::FactorySample    : return QStringLiteral("factorysample:");
			case Base::UserSample       : return QStringLiteral("usersample:");
			case Base::UserVST          : return QStringLiteral("uservst:");
			case Base::Preset           : return QStringLiteral("preset:");
			case Base::FactoryPresets   : return QStringLiteral("factorypreset:");
			case Base::UserLADSPA       : return QStringLiteral("userladspa:");
			case Base::DefaultLADSPA    : return QStringLiteral("defaultladspa:");
			case Base::UserSoundfont    : return QStringLiteral("usersoundfont:");
			case Base::DefaultSoundfont : return QStringLiteral("defaultsoundfont:");
			case Base::UserGIG          : return QStringLiteral("usergig:");
			case Base::DefaultGIG       : return QStringLiteral("defaultgig:");
			case Base::LocalDir         : return QStringLiteral("local:");
			default                     : return QStringLiteral("");
		}
	}

	Base baseLookup(const QString& input)
	{
		if (input.isEmpty()) { return Base::Absolute; };

		for (auto base: relativeBases)
		{
			QString prefix = basePrefix(base);
			if (input.startsWith(prefix)) { return base; }
		}
		return Base::Absolute;
	}




	// Enforce forward slashes for cross-platform compatibility due to limitations of QDir::fromNativeSeparators, see #8107.
	QString serializePath(const QString& input)
	{
		if (input.isEmpty()) { return input; }

		return QString(input).replace("\\", "/");
	}

	QString stripPrefix(const QString& input)
	{
		if (input.isEmpty()) { return input; }

		QString path = serializePath(input);
		return path.mid(basePrefix(baseLookup(path)).length());
	}

	QString cleanName(const QString& input)
	{
		if (input.isEmpty()) { return input; }

		QString path = serializePath(input);
		return stripPrefix(QFileInfo(path).completeBaseName());
	}




	QString oldRelativeUpgrade(const QString& input)
	{
		Base assumedBase = Base::Absolute;

		if (input.isEmpty()) { return basePrefix(assumedBase); }

		QString path = serializePath(input);

		//Check if it's a user sample.
		QString userPath = baseLocation(Base::UserSample) + path;
		QFileInfo userInfo(userPath);
		if (userInfo.exists()) { assumedBase = Base::UserSample; }

		//Check if it's a factory sample
		QString factoryPath = baseLocation(Base::FactorySample) + path;
		QFileInfo factoryInfo(factoryPath);
		if (factoryInfo.exists()) { assumedBase = Base::FactorySample; }

		//Check if it's a VST
		QString vstPath = findInDirs(vstDirs(), path);
		QFileInfo vstInfo(vstPath);
		if (vstInfo.exists()) { assumedBase = Base::UserVST; }

		//Assume we've found the correct base location, return the full path
		return basePrefix(assumedBase) + path;
	}

	QString toAbsolute(const QString& input, bool* error /* = nullptr*/)
	{
		if (input.isEmpty()) { return input; }

		QString path = serializePath(input);
		//First, do no harm to absolute paths
		// Note: Paths starting with a colon (:) are always considered absolute, as they denote a QResource.
		QFileInfo inputFileInfo = QFileInfo(path);
		if (inputFileInfo.isAbsolute())
		{
			if (error) { *error = false; }
			return path;
		}
		//Next, handle old relative paths with no prefix
		QString upgraded = oldRelativeUpgrade(path);
		Base base = baseLookup(upgraded);
		upgraded.remove(0, basePrefix(base).length());
		// A VST path can be in one of several folders
		if (base == Base::UserVST)
		{
			if (error) { *error = false; }
			return findInDirs(vstDirs(), upgraded);
		}
		return baseLocation(base, error) + upgraded;
	}

	QString relativeOrAbsolute(const QString& input, const Base base)
	{
		if (input.isEmpty()) { return input; }

		QString absolutePath = toAbsolute(serializePath(input));
		if (base == Base::Absolute) { return absolutePath; }
		// A VST path can be relative to one of several folders
		if (base == Base::UserVST)
		{
			QString relativePath = relativeToDirs(vstDirs(), absolutePath);
			return relativePath.isNull() ? absolutePath : relativePath;
		}
		bool error;
		QString relativePath = baseQDir(base, &error).relativeFilePath(absolutePath);
		// Return the relative path if it didn't result in a path starting with ..
		// and the baseQDir was resolved properly
		return (relativePath.startsWith("..") || error)
			? absolutePath
			: relativePath;
	}

	QString toShortestRelative(const QString& input, bool allowLocal /* = false*/)
	{
		if (input.isEmpty()) { return basePrefix(Base::Absolute); }

		QString path = serializePath(input);
		QFileInfo inputFileInfo = QFileInfo(path);
		QString absolutePath = inputFileInfo.isAbsolute() ? path : toAbsolute(path);

		Base shortestBase = Base::Absolute;
		QString shortestPath = relativeOrAbsolute(absolutePath, shortestBase);
		for (auto base: relativeBases)
		{
			// Skip local paths when searching for the shortest relative if those
			// are not allowed for that resource
			if (base == Base::LocalDir && !allowLocal) { continue; }

			QString otherPath = relativeOrAbsolute(absolutePath, base);
			if (otherPath.length() < shortestPath.length())
			{
				shortestBase = base;
				shortestPath = otherPath;
			}
		}
		return basePrefix(shortestBase) + relativeOrAbsolute(absolutePath, shortestBase);
	}

	QStringList vstDirs()
	{
		QStringList dirs = { baseLocation(Base::UserVST) };
#ifdef LMMS_BUILD_APPLE
		dirs << QDir::homePath() + "/Library/Audio/Plug-Ins/VST/"
			<< QStringLiteral("/Library/Audio/Plug-Ins/VST/");
#endif
		return uniqueDirs(dirs);
	}

	QStringList uniqueDirs(const QStringList& dirs)
	{
		QStringList result;
		QStringList seen;
		for (const QString& dir : dirs)
		{
			const QString clean = QDir::cleanPath(dir) + "/";
			// Compare the real path, so that a link to a folder counts as that folder
			const QString canonical = QFileInfo(clean).canonicalFilePath();
			const QString key = canonical.isEmpty() ? clean : QDir::cleanPath(canonical) + "/";
			if (seen.contains(key)) { continue; }
			seen << key;
			result << clean;
		}
		return result;
	}

	QString findInDirs(const QStringList& dirs, const QString& relativePath)
	{
		if (dirs.isEmpty()) { return relativePath; }

		for (const QString& dir : dirs)
		{
			const QString path = dir + relativePath;
			if (QFileInfo::exists(path)) { return path; }
		}
		return dirs.first() + relativePath;
	}

	QString relativeToDirs(const QStringList& dirs, const QString& absolutePath)
	{
		for (int i = 0; i < dirs.size(); ++i)
		{
			const QString relativePath = QDir(dirs[i]).relativeFilePath(absolutePath);
			if (relativePath.startsWith("..")) { continue; }
			if (i == 0) { return relativePath; }

			// findInDirs uses the first folder for a missing path, and the first
			// folder that holds the path otherwise. Both must give this folder.
			if (!QFileInfo::exists(absolutePath)) { return QString(); }
			for (int j = 0; j < i; ++j)
			{
				if (QFileInfo::exists(dirs[j] + relativePath)) { return QString(); }
			}
			return relativePath;
		}
		return QString();
	}

	auto stringToPath(std::string_view path) -> std::filesystem::path
	{
#if defined(LMMS_BUILD_WIN32)
		return toWString(path).get();
#else
		// Assume UTF-8 is the narrow encoding on non-Windows
		return path;
#endif
	}

	auto stringToPath(const QString& path) -> std::filesystem::path
	{
#if defined(LMMS_BUILD_WIN32)
		// Cast QString's UTF-16 encoded unsigned short* to wchar_t*
		return reinterpret_cast<const wchar_t*>(toAbsolute(path).utf16());
#else
		// Convert to UTF-8, which we assume is the narrow encoding on non-Windows
		return toAbsolute(path).toStdString();
#endif
	}

	auto pathToString(const std::filesystem::path& path) -> std::string
	{
#if defined(LMMS_BUILD_WIN32)
		const auto utf8String = path.u8string();
		return {reinterpret_cast<const char*>(utf8String.c_str()), utf8String.size()};
#else
		// Assume UTF-8 is the narrow encoding on non-Windows
		return path.string();
#endif
	}

	auto pathToQString(const std::filesystem::path& path) -> QString
	{
#if defined(LMMS_BUILD_WIN32)
		return QString::fromStdWString(path.native());
#else
		return QString::fromStdString(path.native());
#endif
	}

} // namespace lmms::PathUtil
