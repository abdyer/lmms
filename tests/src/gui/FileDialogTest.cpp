/*
 * FileDialogTest.cpp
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

#include <QDeadlineTimer>
#include <QDialogButtonBox>
#include <QLineEdit>
#include <QListView>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTreeView>
#include <QtTest>

#include "FileDialog.h"

using lmms::gui::FileDialog;

class FileDialogTest : public QObject
{
	Q_OBJECT

private:
	QTemporaryDir m_tmp;
	QString m_base;

	void show(FileDialog& dialog, bool bundles, bool detail)
	{
		dialog.setFileMode(QFileDialog::ExistingFile);
		if (bundles) { dialog.setBundleSuffix(".vst"); }
		dialog.setNameFilters({"VST2 plugins (*.vst)"});
		dialog.setViewMode(detail ? QFileDialog::Detail : QFileDialog::List);
		dialog.setDirectory(m_base);
		dialog.show();
		QVERIFY(QTest::qWaitForWindowExposed(&dialog));
	}

	QAbstractItemView* view(FileDialog& dialog, bool detail)
	{
		return detail ? static_cast<QAbstractItemView*>(dialog.findChild<QTreeView*>("treeView"))
			: dialog.findChild<QListView*>("listView");
	}

	//! Wait up to 5 s for the dialog's model to list \a name, and return its index
	QModelIndex row(QAbstractItemView* view, const QString& name)
	{
		QDeadlineTimer deadline{5000};
		do
		{
			const auto model = view->model();
			for (int r = 0; r < model->rowCount(view->rootIndex()); ++r)
			{
				const auto index = model->index(r, 0, view->rootIndex());
				if (index.data().toString() == name) { return index; }
			}
			QTest::qWait(10);
		} while (!deadline.hasExpired());
		return {};
	}

	void doubleClick(QAbstractItemView* view, const QModelIndex& index)
	{
		// A press comes before a real double-click, and Qt's item view needs it
		const auto pos = view->visualRect(index).center();
		QTest::mouseClick(view->viewport(), Qt::LeftButton, {}, pos);
		QTest::mouseDClick(view->viewport(), Qt::LeftButton, {}, pos);
	}

	QString bundle() const { return m_base + "/Foo.vst"; }

private slots:
	void initTestCase()
	{
		QVERIFY(m_tmp.isValid());
		m_base = QDir{m_tmp.path()}.canonicalPath();
		QVERIFY(QDir{m_base}.mkpath("Foo.vst/Contents/MacOS"));
		QVERIFY(QDir{m_base}.mkpath("sub"));
	}

	void initTestCase_data()
	{
		QTest::addColumn<bool>("detail");
		QTest::newRow("list") << false;
		QTest::newRow("detail") << true;
	}

	void doubleClickBundleAccepts()
	{
		QFETCH_GLOBAL(bool, detail);
		FileDialog dialog;
		show(dialog, true, detail);
		auto v = view(dialog, detail);
		doubleClick(v, row(v, "Foo.vst"));
		QCOMPARE(dialog.result(), int{QDialog::Accepted});
		QCOMPARE(dialog.selectedFiles(), QStringList{bundle()});
	}

	void doubleClickFolderBrowses()
	{
		QFETCH_GLOBAL(bool, detail);
		FileDialog dialog;
		show(dialog, true, detail);
		auto v = view(dialog, detail);
		doubleClick(v, row(v, "sub"));
		QVERIFY(dialog.isVisible());
		QCOMPARE(dialog.directory().absolutePath(), m_base + "/sub");
	}

	void openButtonAcceptsBundle()
	{
		QFETCH_GLOBAL(bool, detail);
		FileDialog dialog;
		show(dialog, true, detail);
		auto v = view(dialog, detail);
		QTest::mouseClick(v->viewport(), Qt::LeftButton, {}, v->visualRect(row(v, "Foo.vst")).center());
		auto open = dialog.findChild<QDialogButtonBox*>("buttonBox")->button(QDialogButtonBox::Open);
		QVERIFY(open->isEnabled());
		QTest::mouseClick(open, Qt::LeftButton);
		QCOMPARE(dialog.result(), int{QDialog::Accepted});
		QCOMPARE(dialog.selectedFiles(), QStringList{bundle()});
	}

	void returnKeyAcceptsBundle()
	{
		QFETCH_GLOBAL(bool, detail);
		FileDialog dialog;
		show(dialog, true, detail);
		auto v = view(dialog, detail);
		v->setFocus();
		v->setCurrentIndex(row(v, "Foo.vst"));
		QTest::keyClick(v, Qt::Key_Return);
		QCOMPARE(dialog.result(), int{QDialog::Accepted});
		QCOMPARE(dialog.selectedFiles(), QStringList{bundle()});
	}

	void typedNameAcceptsBundle()
	{
		QFETCH_GLOBAL(bool, detail);
		FileDialog dialog;
		show(dialog, true, detail);
		row(view(dialog, detail), "Foo.vst");
		auto nameEdit = dialog.findChild<QLineEdit*>("fileNameEdit");
		nameEdit->setFocus();
		QTest::keyClicks(nameEdit, "Foo.vst");
		QTest::keyClick(nameEdit, Qt::Key_Return);
		QCOMPARE(dialog.result(), int{QDialog::Accepted});
		QCOMPARE(dialog.selectedFiles(), QStringList{bundle()});
	}

	void otherDialogsBrowseIntoBundle()
	{
		QFETCH_GLOBAL(bool, detail);
		FileDialog dialog;
		show(dialog, false, detail);
		auto v = view(dialog, detail);
		doubleClick(v, row(v, "Foo.vst"));
		QVERIFY(dialog.isVisible());
		QCOMPARE(dialog.directory().absolutePath(), bundle());
	}
};

int main(int argc, char** argv)
{
	// Run without a display, also on CI
	if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) { qputenv("QT_QPA_PLATFORM", "offscreen"); }
	QApplication app{argc, argv};
	FileDialogTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "FileDialogTest.moc"
