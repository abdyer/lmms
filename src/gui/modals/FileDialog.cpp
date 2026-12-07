/*
 * FileDialog.cpp - implementation of class FileDialog
 *
 * Copyright (c) 2014 Lukas W <lukaswhl/at/gmail.com>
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

#include <QFileIconProvider>
#include <QFileSystemModel>
#include <QKeyEvent>
#include <QLineEdit>
#include <QList>
#include <QUrl>
#include <QListView>
#include <QMouseEvent>
#include <QTreeView>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QStringList>

#include "ConfigManager.h"
#include "PathUtil.h"
#include "SampleDecoder.h"
#include "FileBrowser.h"
#include "embed.h"

#include "FileDialog.h"

namespace lmms::gui
{

class LMMSFileIconProvider : public QFileIconProvider
{
public:
	LMMSFileIconProvider() : QFileIconProvider(),
		m_directoryIcon(embed::getIconPixmap("folder"))
	{}

	QIcon icon(const QFileInfo& info) const override
	{
		// Piggyback the info detection in FileItem
		if (info.isDir()) { return m_directoryIcon; }
		FileItem fileItem = FileItem(info.fileName(), info.dir().path());
		return fileItem.icon(0);
	}

private:
	QIcon m_directoryIcon;
};


FileDialog::FileDialog( QWidget *parent, const QString &caption,
					   const QString &directory, const QString &filter ) :
	QFileDialog( parent, caption, directory, filter )
{
	setOption( QFileDialog::DontUseCustomDirectoryIcons );
	setOption( QFileDialog::DontUseNativeDialog );

	setIconProvider(new LMMSFileIconProvider());

#ifdef LMMS_BUILD_LINUX
	QList<QUrl> urls;
#else
	QList<QUrl> urls = sidebarUrls();
#endif

	QDir desktopDir;
	desktopDir.setPath(QStandardPaths::writableLocation(QStandardPaths::DesktopLocation));
	if (desktopDir.exists())
	{
		urls << QUrl::fromLocalFile(desktopDir.absolutePath());
	}
	
	QDir downloadDir(QDir::homePath() + "/Downloads");
	if (!downloadDir.exists())
	{
		downloadDir.setPath(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
	}
	if (downloadDir.exists())
	{
		urls << QUrl::fromLocalFile(downloadDir.absolutePath());
	}

	QDir musicDir;
	musicDir.setPath(QStandardPaths::writableLocation(QStandardPaths::MusicLocation));
	if (musicDir.exists())
	{
		urls << QUrl::fromLocalFile(musicDir.absolutePath());
	}

	urls << QUrl::fromLocalFile(ConfigManager::inst()->workingDir());
	
	// Add `/Volumes` directory on OS X systems, this allows the user to browse
	// external disk drives.
#ifdef LMMS_BUILD_APPLE
	QDir volumesDir( QDir("/Volumes") );
	if ( volumesDir.exists() )
		urls << QUrl::fromLocalFile( volumesDir.absolutePath() );
#endif

#ifdef LMMS_BUILD_LINUX

	// FileSystem types : https://www.javatpoint.com/linux-file-system
	QStringList usableFileSystems = {"ext", "ext2", "ext3", "ext4", "jfs", "reiserfs", "ntfs3", "fuse.sshfs", "fuseblk"};

	for(QStorageInfo storage : QStorageInfo::mountedVolumes())
	{
		storage.refresh();

		if (usableFileSystems.contains(QString(storage.fileSystemType()), Qt::CaseInsensitive) && storage.isValid() && storage.isReady())
		{			
			urls << QUrl::fromLocalFile(storage.rootPath());	
		}
	}
#endif

	setSidebarUrls(urls);
}


QString FileDialog::getExistingDirectory(QWidget *parent,
										const QString &caption,
										const QString &directory,
										QFileDialog::Options options)
{
	FileDialog dialog(parent, caption, directory, QString());
	dialog.setFileMode(QFileDialog::Directory);
	dialog.setOptions(dialog.options() | options);
	if (dialog.exec() == QDialog::Accepted) {
		return dialog.selectedFiles().value(0);
	}
	return QString();
}

QString FileDialog::getOpenFileName(QWidget *parent,
									const QString &caption,
									const QString &directory,
									const QString &filter,
									QString *selectedFilter)
{
	FileDialog dialog(parent, caption, directory, filter);
	if (selectedFilter && !selectedFilter->isEmpty())
		dialog.selectNameFilter(*selectedFilter);
	if (dialog.exec() == QDialog::Accepted) {
		if (selectedFilter)
			*selectedFilter = dialog.selectedNameFilter();
		return dialog.selectedFiles().value(0);
	}
	return QString();
}


void FileDialog::clearSelection()
{
	auto view = findChild<QListView*>();
	Q_ASSERT( view );
	view->clearSelection();
}

void FileDialog::setBundleSuffix(const QString& suffix)
{
	m_bundleSuffix = suffix;

	// The object names come from Qt's own dialog layout, the same in Qt 5 and Qt 6
	const auto views = {static_cast<QAbstractItemView*>(findChild<QListView*>("listView")),
		static_cast<QAbstractItemView*>(findChild<QTreeView*>("treeView"))};
	for (auto view : views)
	{
		if (!view) { continue; }
		// Qt opens folders in the view's "activated" signal, so stop the events before the view gets them
		view->installEventFilter(this);
		view->viewport()->installEventFilter(this);
		// Qt does not put a selected folder in the file name box, so Open stays off unless we do it
		connect(view->selectionModel(), &QItemSelectionModel::currentChanged,
			this, [this](const QModelIndex& current) { showBundleName(current); });
	}
}


void FileDialog::accept()
{
	const QStringList files = selectedFiles();
	if (files.size() == 1 && isBundle(files.first()))
	{
		// QFileDialog::accept() opens folders, so close the dialog here
		emit filesSelected(files);
		emit fileSelected(files.first());
		QDialog::accept();
		return;
	}
	QFileDialog::accept();
}


bool FileDialog::eventFilter(QObject* watched, QEvent* event)
{
	auto index = QModelIndex{};
	if (event->type() == QEvent::MouseButtonDblClick)
	{
		auto view = qobject_cast<QAbstractItemView*>(watched->parent());
		if (view && view->viewport() == watched)
		{
			index = view->indexAt(static_cast<QMouseEvent*>(event)->pos());
		}
	}
	else if (event->type() == QEvent::KeyPress)
	{
		const int key = static_cast<QKeyEvent*>(event)->key();
		auto view = qobject_cast<QAbstractItemView*>(watched);
		if (view && (key == Qt::Key_Return || key == Qt::Key_Enter)) { index = view->currentIndex(); }
	}

	if (index.isValid() && isBundle(index.data(QFileSystemModel::FilePathRole).toString()))
	{
		showBundleName(index);
		accept();
		return true;
	}
	return QFileDialog::eventFilter(watched, event);
}


bool FileDialog::isBundle(const QString& path) const
{
	return !m_bundleSuffix.isEmpty() && path.endsWith(m_bundleSuffix, Qt::CaseInsensitive)
		&& QFileInfo{path}.isDir();
}


void FileDialog::showBundleName(const QModelIndex& index)
{
	const QString path = index.data(QFileSystemModel::FilePathRole).toString();
	auto nameEdit = findChild<QLineEdit*>("fileNameEdit");
	// Like Qt, do not change the name while the user types in it
	if (nameEdit && !nameEdit->hasFocus() && isBundle(path)) { nameEdit->setText(QFileInfo{path}.fileName()); }
}


QString FileDialog::openAudioFile(const QString& previousFile)
{
	auto openFileDialog = FileDialog(nullptr, tr("Open audio file"));
	auto dir = !previousFile.isEmpty() ? QFileInfo(PathUtil::toAbsolute(previousFile)).absolutePath() : ConfigManager::inst()->userSamplesDir();

	// change dir to position of previously opened file
	openFileDialog.setDirectory(dir);
	openFileDialog.setFileMode(QFileDialog::ExistingFiles);

	// set filters
	auto fileTypes = QStringList{};
	auto allFileTypes = QStringList{};
	auto nameFilters = QStringList{};
	const auto& supportedAudioTypes = SampleDecoder::supportedAudioTypes();

	for (const auto& audioType : supportedAudioTypes)
	{
		const auto name = QString::fromStdString(audioType.name);
		const auto extension = QString::fromStdString(audioType.extension);
		const auto displayExtension = QString{"*.%1"}.arg(extension);
		fileTypes.append(QString{"%1 (%2)"}.arg(tr("%1 files").arg(name), displayExtension));
		allFileTypes.append(displayExtension);
	}

	nameFilters.append(QString{"%1 (%2)"}.arg(tr("All audio files"), allFileTypes.join(" ")));
	nameFilters.append(fileTypes);
	nameFilters.append(QString("%1 (*)").arg(tr("Other files")));

	openFileDialog.setNameFilters(nameFilters);

	if (!previousFile.isEmpty())
	{
		// select previously opened file
		openFileDialog.selectFile(QFileInfo{previousFile}.fileName());
	}

	if (openFileDialog.exec() == QDialog::Accepted)
	{
		if (openFileDialog.selectedFiles().isEmpty()) { return ""; }

		return PathUtil::toShortestRelative(openFileDialog.selectedFiles()[0]);
	}

	return "";
}

QString FileDialog::openWaveformFile(const QString& previousFile)
{
	return openAudioFile(
		previousFile.isEmpty() ? ConfigManager::inst()->factorySamplesDir() + "waveforms/10saw.flac" : previousFile);
}

} // namespace lmms::gui
