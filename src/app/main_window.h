#pragma once

#include "canvas.h"
#include "exif_reader.h"

#include <QMainWindow>
#include <QStringList>
#include <QThreadPool>

class QAction;
class QActionGroup;
class QDockWidget;
class QFileSystemModel;
class QLabel;
class QScrollBar;
class QSlider;
class QTextBrowser;
class QTreeView;

namespace clona
{

/// Top-level Qt Widgets window providing menus, left folder tree dock, right EXIF dock,
/// central shortcuts, QSettings persistence, and Browse scrollbar + tile-size slider.
class MainWindow : public QMainWindow
{
	Q_OBJECT

public:
	explicit MainWindow(const QStringList & initialArgs, QWidget * parent = nullptr);
	~MainWindow() override;

private:
	void setupCentralArea();
	void setupFolderDock();
	void setupExifDock();
	void setupMenus();
	void setupStatusBar();
	void loadSettings();
	void saveSettings() const;
	void openFileDialog();
	void openDirectoryDialog();
	void showHelpDialog();
	void showAboutDialog();
	void syncFolderTree(const QString & dirPath);
	void requestExifRefresh(const QString & path);
	void applyExifSummary(const ExifSummary & summary);
	void toggleFullscreen();
	void exitFullscreen();
	void updateStatus();

	Canvas * m_canvas = nullptr;
	QWidget * m_canvasContainer = nullptr;
	QScrollBar * m_scrollBar = nullptr;

	QDockWidget * m_folderDock = nullptr;
	QFileSystemModel * m_fsModel = nullptr;
	QTreeView * m_folderTree = nullptr;

	QDockWidget * m_exifDock = nullptr;
	QTextBrowser * m_exifView = nullptr;
	QString m_pendingExifPath;
	/// Reads EXIF off the GUI thread. Owned by the window so that its tasks finish before the window is destroyed.
	QThreadPool m_exifPool;

	QActionGroup * m_viewModeGroup = nullptr;
	QActionGroup * m_upscalerGroup = nullptr;
	QActionGroup * m_downscalerGroup = nullptr;
	QAction * m_gamutAct = nullptr;
	QAction * m_ultraHdrAct = nullptr;
	QLabel * m_tileSizeLabel = nullptr;
	QSlider * m_tileSizeSlider = nullptr;
};

} // namespace clona
