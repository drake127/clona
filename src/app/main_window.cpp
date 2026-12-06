#include "main_window.h"
#include "image_loader.h"

#include <QActionGroup>
#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QFileDialog>
#include <QFileSystemModel>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMenuBar>
#include <QMessageBox>
#include <QMetaObject>
#include <QRunnable>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QStatusBar>
#include <QTextBrowser>
#include <QTreeView>
#include <QVBoxLayout>

#include <cstdlib>

namespace clona
{

using namespace render;

namespace
{

void syncActionGroup(QActionGroup * group, int value)
{
	if (!group)
		return;
	for (QAction * act : group->actions())
	{
		if (act->data().toInt() == value)
		{
			act->setChecked(true);
			break;
		}
	}
}

QAction * addAppAction(QMenu * menu, const QString & text, const QKeySequence & shortcut = {})
{
	QAction * act = menu->addAction(text, shortcut);
	if (!shortcut.isEmpty())
	{
		act->setShortcutContext(Qt::ApplicationShortcut);
	}
	return act;
}

} // namespace

MainWindow::MainWindow(const QStringList & initialArgs, QWidget * parent) : QMainWindow(parent)
{
	setupCentralArea();
	setupFolderDock();
	setupExifDock();
	setupMenus();
	setupStatusBar();
	loadSettings();

	// Queued: the renderer fails inside expose/paint handling, which must not run a modal dialog.
	connect(
	    m_canvas, &Canvas::rendererFailed, this,
	    [this](const QString & reason)
	    {
		    QMessageBox::critical(this, QStringLiteral("Clona"),
			                      tr("Clona cannot display images in this session.\n\n%1").arg(reason));
		    QCoreApplication::exit(EXIT_FAILURE);
	    },
	    Qt::QueuedConnection);
	connect(m_canvas, &Canvas::statusChanged, this, &MainWindow::updateStatus);
	connect(m_canvas, &Canvas::activeFileChanged, this, &MainWindow::requestExifRefresh);
	connect(m_canvas, &Canvas::viewModeChanged, this,
	        [this](ViewMode m)
	        {
		        syncActionGroup(m_viewModeGroup, static_cast<int>(m));
		        const bool isBrowse = (m == ViewMode::Browse);
		        m_tileSizeLabel->setVisible(isBrowse);
		        m_tileSizeSlider->setVisible(isBrowse);
		        if (!isBrowse)
			        m_scrollBar->hide();
	        });
	connect(m_canvas, &Canvas::browseTileSizeChanged, this,
	        [this](int px)
	        {
		        if (m_tileSizeSlider->value() != px)
			        m_tileSizeSlider->setValue(px);
	        });
	connect(m_canvas, &Canvas::scrollStateChanged, this,
	        [this](int val, int max, int pageStep)
	        {
		        const QSignalBlocker block(m_scrollBar);
		        m_scrollBar->setRange(0, max);
		        m_scrollBar->setPageStep(pageStep);
		        m_scrollBar->setValue(val);
		        m_scrollBar->setVisible(m_canvas->viewMode() == ViewMode::Browse && max > 0);
	        });
	connect(m_canvas, &Canvas::upscalerChanged, this,
	        [this](Upscaler m) { syncActionGroup(m_upscalerGroup, static_cast<int>(m)); });
	connect(m_canvas, &Canvas::gamutOverlayChanged, this,
	        [this](bool enabled)
	        {
		        if (m_gamutAct)
			        m_gamutAct->setChecked(enabled);
	        });
	connect(m_canvas, &Canvas::ultraHdrChanged, this,
	        [this](bool enabled)
	        {
		        if (m_ultraHdrAct)
			        m_ultraHdrAct->setChecked(enabled);
	        });
	connect(m_canvas, &Canvas::fullscreenToggleRequested, this, &MainWindow::toggleFullscreen);
	connect(m_canvas, &Canvas::exitFullscreenRequested, this, &MainWindow::exitFullscreen);
	connect(m_canvas, &Canvas::quitRequested, this, &QWidget::close);

	if (!initialArgs.isEmpty())
	{
		auto [files, startIdx] = buildFileList(initialArgs);
		m_canvas->setFiles(std::move(files), startIdx);
		syncFolderTree(m_canvas->currentDirectory());
	}
	else
	{
		syncFolderTree(QDir::homePath());
		updateStatus();
	}
}

MainWindow::~MainWindow()
{
	saveSettings();
	m_exifPool.clear(); // The pool's destructor then waits only for the read in progress.
}

void MainWindow::setupCentralArea()
{
	m_canvas = new Canvas();
	m_canvasContainer = QWidget::createWindowContainer(m_canvas, this);
	m_canvasContainer->setFocusPolicy(Qt::StrongFocus);

	m_scrollBar = new QScrollBar(Qt::Vertical, this);
	m_scrollBar->setFocusPolicy(Qt::NoFocus);
	m_scrollBar->hide();
	connect(m_scrollBar, &QScrollBar::valueChanged, m_canvas, &Canvas::setScrollY);

	auto * central = new QWidget(this);
	auto * layout = new QHBoxLayout(central);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(0);
	layout->addWidget(m_canvasContainer, 1);
	layout->addWidget(m_scrollBar);
	setCentralWidget(central);
}

void MainWindow::setupFolderDock()
{
	m_folderDock = new QDockWidget(tr("Folders"), this);
	m_folderDock->setObjectName(QStringLiteral("FoldersDock"));
	m_folderDock->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);

	m_fsModel = new QFileSystemModel(this);
	m_fsModel->setFilter(QDir::AllDirs | QDir::NoDotAndDotDot);
	m_fsModel->setRootPath(QDir::rootPath());

	m_folderTree = new QTreeView(m_folderDock);
	m_folderTree->setModel(m_fsModel);
	m_folderTree->setRootIndex(m_fsModel->index(QDir::rootPath()));
	m_folderTree->setHeaderHidden(true);
	m_folderTree->hideColumn(1); // Size
	m_folderTree->hideColumn(2); // Type
	m_folderTree->hideColumn(3); // Date Modified
	m_folderTree->setMinimumWidth(200);

	connect(m_folderTree, &QTreeView::clicked, this,
	        [this](const QModelIndex & idx)
	        {
		        const QString dir = m_fsModel->filePath(idx);
		        if (dir.isEmpty())
			        return;
		        auto [files, startIdx] = buildFileList({dir});
		        m_canvas->setFiles(std::move(files), startIdx);
		        m_canvasContainer->setFocus();
	        });

	m_folderDock->setWidget(m_folderTree);
	addDockWidget(Qt::LeftDockWidgetArea, m_folderDock);
	m_folderDock->hide(); // Toggleable with F9 (or restored from QSettings).
}

void MainWindow::setupExifDock()
{
	m_exifDock = new QDockWidget(tr("EXIF Info"), this);
	m_exifDock->setObjectName(QStringLiteral("ExifDock"));
	m_exifDock->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);

	m_exifView = new QTextBrowser(m_exifDock);
	m_exifView->setFrameShape(QFrame::NoFrame);
	m_exifView->setOpenExternalLinks(false);
	m_exifView->setLineWrapMode(QTextEdit::WidgetWidth);
	m_exifView->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
	m_exifView->viewport()->setAutoFillBackground(false);
	m_exifView->document()->setDocumentMargin(10);
	m_exifView->setMinimumWidth(220);

	m_exifDock->setWidget(m_exifView);
	addDockWidget(Qt::RightDockWidgetArea, m_exifDock);
	m_exifDock->hide(); // Toggleable with I (or restored from QSettings).

	connect(m_exifDock, &QDockWidget::visibilityChanged, this,
	        [this](bool visible)
	        {
		        if (visible)
			        requestExifRefresh(m_canvas->activeFilePath());
	        });
}

void MainWindow::setupMenus()
{
	// File menu
	QMenu * fileMenu = menuBar()->addMenu(tr("&File"));

	connect(addAppAction(fileMenu, tr("&Open File..."), QKeySequence::Open), &QAction::triggered, this,
	        &MainWindow::openFileDialog);
	connect(addAppAction(fileMenu, tr("Open &Directory..."), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_O)),
	        &QAction::triggered, this, &MainWindow::openDirectoryDialog);
	fileMenu->addSeparator();
	connect(addAppAction(fileMenu, tr("Move to &Trash"), QKeySequence::Delete), &QAction::triggered, this,
	        [this] { m_canvas->deleteActiveFile(false); });
	connect(addAppAction(fileMenu, tr("Delete &Permanently"), QKeySequence(Qt::SHIFT | Qt::Key_Delete)),
	        &QAction::triggered, this, [this] { m_canvas->deleteActiveFile(true); });
	fileMenu->addSeparator();
	connect(addAppAction(fileMenu, tr("&Quit"), QKeySequence::Quit), &QAction::triggered, this, &QWidget::close);

	// View menu
	QMenu * viewMenu = menuBar()->addMenu(tr("&View"));

	m_viewModeGroup = new QActionGroup(this);
	m_viewModeGroup->setExclusive(true);
	auto addViewMode = [&](const QString & label, ViewMode mode, Qt::Key key, bool checked = false)
	{
		QAction * act = addAppAction(viewMenu, label, QKeySequence(Qt::ALT | key));
		act->setCheckable(true);
		act->setChecked(checked);
		act->setData(static_cast<int>(mode));
		m_viewModeGroup->addAction(act);
		connect(act, &QAction::triggered, this, [this, mode] { m_canvas->setViewMode(mode); });
	};
	addViewMode(tr("&Single Photo"), ViewMode::Single, Qt::Key_1, true);
	addViewMode(tr("&Filmstrip (3-up)"), ViewMode::Filmstrip, Qt::Key_2);
	addViewMode(tr("&Browse Grid"), ViewMode::Browse, Qt::Key_3);

	viewMenu->addSeparator();

	QAction * folderAct = m_folderDock->toggleViewAction();
	folderAct->setText(tr("F&olders Panel"));
	folderAct->setShortcut(QKeySequence(Qt::Key_F9));
	folderAct->setShortcutContext(Qt::ApplicationShortcut);
	viewMenu->addAction(folderAct);

	QAction * exifAct = m_exifDock->toggleViewAction();
	exifAct->setText(tr("&EXIF Info Panel"));
	exifAct->setShortcut(QKeySequence(Qt::Key_I));
	exifAct->setShortcutContext(Qt::ApplicationShortcut);
	viewMenu->addAction(exifAct);

	viewMenu->addSeparator();

	QMenu * upMenu = viewMenu->addMenu(tr("&Upscaler (libplacebo)"));
	m_upscalerGroup = new QActionGroup(this);
	m_upscalerGroup->setExclusive(true);
	auto addUpscaler = [&](const QString & label, Upscaler mode, bool checked = false)
	{
		QAction * act = upMenu->addAction(label);
		act->setCheckable(true);
		act->setChecked(checked);
		act->setData(static_cast<int>(mode));
		m_upscalerGroup->addAction(act);
		connect(act, &QAction::triggered, this, [this, mode] { m_canvas->setUpscaler(mode); });
	};
	addUpscaler(tr("&Auto (Nearest ≥ 400%)"), Upscaler::AutoNearest, true);
	addUpscaler(tr("&EWA LanczosSharp (smooth)"), Upscaler::EwaLanczosSharp);
	addUpscaler(tr("&Nearest (pixelized)"), Upscaler::Nearest);

	connect(addAppAction(viewMenu, tr("Toggle &Pixelized (Nearest)"), QKeySequence(Qt::Key_N)), &QAction::triggered,
	        m_canvas, &Canvas::togglePixelized);

	QMenu * downMenu = viewMenu->addMenu(tr("&Downscaler (libplacebo)"));
	m_downscalerGroup = new QActionGroup(this);
	m_downscalerGroup->setExclusive(true);
	auto addDownscaler = [&](const QString & label, Downscaler filter, bool checked = false)
	{
		QAction * act = downMenu->addAction(label);
		act->setCheckable(true);
		act->setChecked(checked);
		act->setData(static_cast<int>(filter));
		m_downscalerGroup->addAction(act);
		connect(act, &QAction::triggered, this, [this, filter] { m_canvas->setDownscaler(filter); });
	};
	addDownscaler(tr("&Hermite (sharp, minimal ringing)"), Downscaler::Hermite, true);
	addDownscaler(tr("&Mitchell (balanced)"), Downscaler::Mitchell);

	m_gamutAct = addAppAction(viewMenu, tr("&Gamut Overlay (Out-of-sRGB)"), QKeySequence(Qt::Key_G));
	m_gamutAct->setCheckable(true);
	connect(m_gamutAct, &QAction::toggled, m_canvas, &Canvas::setGamutOverlay);

	m_ultraHdrAct = addAppAction(viewMenu, tr("Ultra &HDR Gain Map"), QKeySequence(Qt::Key_H));
	m_ultraHdrAct->setCheckable(true);
	connect(m_ultraHdrAct, &QAction::toggled, m_canvas, &Canvas::setUltraHdrEnabled);

	viewMenu->addSeparator();

	connect(addAppAction(viewMenu, tr("&Fit to Window"), QKeySequence(Qt::Key_0)), &QAction::triggered, m_canvas,
	        &Canvas::resetFit);
	connect(addAppAction(viewMenu, tr("&Actual Size (1:1 physical)"), QKeySequence(Qt::Key_1)), &QAction::triggered,
	        m_canvas, &Canvas::setOneToOne);
	connect(addAppAction(viewMenu, tr("Zoom &In"), QKeySequence::ZoomIn), &QAction::triggered, this,
	        [this] { m_canvas->zoomBy(1.25f); });
	connect(addAppAction(viewMenu, tr("Zoom &Out"), QKeySequence::ZoomOut), &QAction::triggered, this,
	        [this] { m_canvas->zoomBy(0.8f); });
	viewMenu->addSeparator();
	connect(addAppAction(viewMenu, tr("F&ullscreen"), QKeySequence(Qt::Key_F11)), &QAction::triggered, this,
	        &MainWindow::toggleFullscreen);

	// Navigate menu
	QMenu * navMenu = menuBar()->addMenu(tr("&Navigate"));

	connect(addAppAction(navMenu, tr("&Previous Image"), QKeySequence(Qt::Key_Left)), &QAction::triggered, this,
	        [this] { m_canvas->stepImage(-1); });
	connect(addAppAction(navMenu, tr("&Next Image"), QKeySequence(Qt::Key_Right)), &QAction::triggered, this,
	        [this] { m_canvas->stepImage(+1); });
	navMenu->addSeparator();
	connect(addAppAction(navMenu, tr("&First Image"), QKeySequence(Qt::Key_Home)), &QAction::triggered, this,
	        [this] { m_canvas->jumpTo(0); });
	connect(addAppAction(navMenu, tr("&Last Image"), QKeySequence(Qt::Key_End)), &QAction::triggered, m_canvas,
	        &Canvas::jumpToLast);

	// Help menu
	QMenu * helpMenu = menuBar()->addMenu(tr("&Help"));

	connect(addAppAction(helpMenu, tr("&Keyboard Shortcuts && Manual"), QKeySequence::HelpContents),
	        &QAction::triggered, this, &MainWindow::showHelpDialog);
	helpMenu->addSeparator();
	connect(helpMenu->addAction(tr("&About Clona")), &QAction::triggered, this, &MainWindow::showAboutDialog);
}

void MainWindow::setupStatusBar()
{
	m_tileSizeLabel = new QLabel(tr("Tile size:"), this);
	m_tileSizeSlider = new QSlider(Qt::Horizontal, this);
	m_tileSizeSlider->setRange(Canvas::kMinTileSize, Canvas::kMaxTileSize);
	m_tileSizeSlider->setSingleStep(20);
	m_tileSizeSlider->setPageStep(80);
	m_tileSizeSlider->setValue(Canvas::kDefaultTileSize);
	m_tileSizeSlider->setFixedWidth(180);
	m_tileSizeSlider->setFocusPolicy(Qt::NoFocus);

	connect(m_tileSizeSlider, &QSlider::valueChanged, m_canvas, &Canvas::setBrowseTileSize);

	statusBar()->addPermanentWidget(m_tileSizeLabel);
	statusBar()->addPermanentWidget(m_tileSizeSlider);
	m_tileSizeLabel->hide();
	m_tileSizeSlider->hide();
}

void MainWindow::loadSettings()
{
	QSettings s(QStringLiteral("clona"), QStringLiteral("clona"));
	if (const QByteArray geom = s.value(QStringLiteral("window/geometry")).toByteArray(); !geom.isEmpty())
	{
		restoreGeometry(geom);
	}
	else
	{
		resize(1600, 960);
	}
	if (const QByteArray state = s.value(QStringLiteral("window/state")).toByteArray(); !state.isEmpty())
	{
		restoreState(state);
	}

	const int tileSz = s.value(QStringLiteral("view/browseTileSize"), Canvas::kDefaultTileSize).toInt();
	m_canvas->setBrowseTileSize(tileSz);
	m_tileSizeSlider->setValue(m_canvas->browseTileSize());

	const int up = s.value(QStringLiteral("view/upscaler"), static_cast<int>(Upscaler::AutoNearest)).toInt();
	if (up >= static_cast<int>(Upscaler::AutoNearest) && up <= static_cast<int>(Upscaler::Nearest))
	{
		m_canvas->setUpscaler(static_cast<Upscaler>(up));
		syncActionGroup(m_upscalerGroup, up);
	}

	const int down = s.value(QStringLiteral("view/downscaler"), static_cast<int>(Downscaler::Hermite)).toInt();
	if (down == static_cast<int>(Downscaler::Hermite) || down == static_cast<int>(Downscaler::Mitchell))
	{
		m_canvas->setDownscaler(static_cast<Downscaler>(down));
		syncActionGroup(m_downscalerGroup, down);
	}

	const bool uhdr = s.value(QStringLiteral("view/ultraHdr"), true).toBool();
	m_canvas->setUltraHdrEnabled(uhdr);
	if (m_ultraHdrAct)
		m_ultraHdrAct->setChecked(uhdr);
}

void MainWindow::saveSettings() const
{
	QSettings s(QStringLiteral("clona"), QStringLiteral("clona"));
	if (!isFullScreen())
	{
		s.setValue(QStringLiteral("window/geometry"), saveGeometry());
		s.setValue(QStringLiteral("window/state"), saveState());
	}
	s.setValue(QStringLiteral("view/browseTileSize"), m_canvas->browseTileSize());
	s.setValue(QStringLiteral("view/upscaler"), static_cast<int>(m_canvas->upscaler()));
	s.setValue(QStringLiteral("view/downscaler"), static_cast<int>(m_canvas->downscaler()));
	s.setValue(QStringLiteral("view/ultraHdr"), m_canvas->ultraHdrEnabled());
}

void MainWindow::syncFolderTree(const QString & dirPath)
{
	const QModelIndex idx = m_fsModel->index(dirPath);
	if (!idx.isValid())
		return;
	m_folderTree->setCurrentIndex(idx);
	m_folderTree->scrollTo(idx, QAbstractItemView::PositionAtCenter);
}

void MainWindow::requestExifRefresh(const QString & path)
{
	m_pendingExifPath = path;
	if (!m_exifDock || !m_exifDock->isVisible())
		return;
	if (path.isEmpty())
	{
		applyExifSummary({});
		return;
	}

	// Read EXIF metadata off the GUI thread so browsing stays 100% responsive.
	// m_exifPool finishes this task before the window is destroyed, and ~QObject drops the queued call.
	m_exifPool.start(QRunnable::create(
	    [this, path]
	    {
		    ExifSummary summary = readExifMetadata(path);
		    QMetaObject::invokeMethod(
		        this,
		        [this, path, s = std::move(summary)]()
		        {
			        if (m_pendingExifPath == path)
				        applyExifSummary(s);
		        },
		        Qt::QueuedConnection);
	    }));
}

void MainWindow::applyExifSummary(const ExifSummary & s)
{
	QString html = QStringLiteral("<style>"
	                              "table { width: 100%; border-collapse: collapse; }"
	                              "td.k { font-weight: bold; text-align: right; vertical-align: top; "
	                              "       white-space: nowrap; padding: 3px 10px 3px 0; }"
	                              "td.v { text-align: left; vertical-align: top; padding: 3px 0; }"
	                              "</style><table>");

	auto addRow = [&](const QString & label, const QString & val)
	{
		if (val.isEmpty())
			return;
		html += QStringLiteral("<tr><td class='k'>%1</td><td class='v'>%2</td></tr>")
		            .arg(label.toHtmlEscaped(), val.toHtmlEscaped());
	};

	addRow(tr("File"), s.fileName);
	addRow(tr("Size"), s.fileSize);
	addRow(tr("Dimensions"), s.dimensions);
	addRow(tr("Color Space"), s.colorSpace);
	addRow(tr("HDR Gain Map"), s.hdrGainMap);
	addRow(tr("Camera"), s.camera);
	addRow(tr("Lens"), s.lens);
	addRow(tr("Focal Length"), s.focalLength);
	addRow(tr("Aperture"), s.aperture);
	addRow(tr("Shutter"), s.shutterSpeed);
	addRow(tr("ISO"), s.iso);
	addRow(tr("Exposure"), s.exposureBias);
	addRow(tr("Date Taken"), s.dateTaken);
	addRow(tr("Software"), s.software);

	html += QStringLiteral("</table>");
	m_exifView->setHtml(html);
}

void MainWindow::openFileDialog()
{
	const QString file =
	    QFileDialog::getOpenFileName(this, tr("Open Image"), m_canvas->currentDirectory(), imageFileDialogFilter());
	if (file.isEmpty())
		return;
	auto [files, startIdx] = buildFileList({file});
	m_canvas->setFiles(std::move(files), startIdx);
	syncFolderTree(m_canvas->currentDirectory());
	m_canvasContainer->setFocus();
}

void MainWindow::openDirectoryDialog()
{
	const QString dir = QFileDialog::getExistingDirectory(this, tr("Open Directory"), m_canvas->currentDirectory());
	if (dir.isEmpty())
		return;
	auto [files, startIdx] = buildFileList({dir});
	m_canvas->setFiles(std::move(files), startIdx);
	syncFolderTree(dir);
	m_canvasContainer->setFocus();
}

void MainWindow::showHelpDialog()
{
	QDialog dlg(this);
	dlg.setWindowTitle(tr("Clona — Manual & Keyboard Shortcuts"));
	dlg.resize(640, 560);

	auto * browser = new QTextBrowser(&dlg);
	browser->setOpenExternalLinks(true);
	browser->setHtml(tr(R"(
        <h2>Clona %1</h2>
        <p>Color-managed wide-gamut photo browser &amp; viewer for Wayland
        (Vulkan + libplacebo + <code>wp_color_management_v1</code>).</p>

        <h3>View Modes</h3>
        <table cellspacing="4">
          <tr><td><b>Alt+1</b></td><td>Single Photo (full physical resolution)</td></tr>
          <tr><td><b>Alt+2</b></td><td>Filmstrip (3-up centered comparison)</td></tr>
          <tr><td><b>Alt+3</b> / <b>B</b> / <b>Tab</b></td><td>Browse Grid (dynamic Gwenview-style grid)</td></tr>
          <tr><td><b>Enter</b></td><td>Open selected photo in Single mode</td></tr>
          <tr><td><b>Double-click</b></td><td>Open photo in Single mode (or toggle Fit / 1:1)</td></tr>
          <tr><td><b>Esc</b></td><td>Return to Browse Grid (or exit Fullscreen)</td></tr>
          <tr><td><b>F</b> / <b>F11</b></td><td>Toggle Fullscreen</td></tr>
        </table>

        <h3>Navigation</h3>
        <table cellspacing="4">
          <tr><td><b>Right</b> / <b>Space</b> / <b>J</b></td><td>Next photo</td></tr>
          <tr><td><b>Left</b> / <b>Backspace</b> / <b>K</b></td><td>Previous photo</td></tr>
          <tr><td><b>Up / Down</b></td><td>Previous / Next row in Browse Grid</td></tr>
          <tr><td><b>PageUp / PageDown</b></td><td>Previous / Next page</td></tr>
          <tr><td><b>Home / End</b></td><td>First / Last photo</td></tr>
        </table>

        <h3>Zoom, Scaling &amp; Color Analysis</h3>
        <table cellspacing="4">
          <tr><td><b>Mouse Wheel</b></td><td>Zoom to cursor (Single/Filmstrip) or smooth scroll (Browse)</td></tr>
          <tr><td><b>Ctrl + Wheel</b> / <b>Tile slider</b></td><td>Adjust Browse Grid tile size</td></tr>
          <tr><td><b>Left-drag</b></td><td>Pan zoomed photo</td></tr>
          <tr><td><b>0</b> / <b>1</b></td><td>Fit to Window / Actual Size (1:1 physical panel pixels)</td></tr>
          <tr><td><b>Ctrl++</b> / <b>=</b>, <b>Ctrl+-</b></td><td>Zoom In / Zoom Out</td></tr>
          <tr><td><b>N</b></td><td>Toggle Pixelized (<code>Nearest</code>) upscaler for raw pixel inspection</td></tr>
          <tr><td><b>G</b></td><td>Toggle GPU Gamut Overlay (magenta = out-of-sRGB, amber = HDR &gt; 1.0)</td></tr>
          <tr><td><b>H</b></td><td>Toggle gain map HDR (ISO 21496-1 reconstruction on the GPU)</td></tr>
        </table>

        <h3>Panels &amp; File Actions</h3>
        <table cellspacing="4">
          <tr><td><b>F9</b></td><td>Toggle Folders tree panel</td></tr>
          <tr><td><b>I</b></td><td>Toggle EXIF Info panel (with gain map detection)</td></tr>
          <tr><td><b>Ctrl+O</b> / <b>Ctrl+Shift+O</b></td><td>Open File / Open Directory</td></tr>
          <tr><td><b>Delete</b> / <b>Shift+Delete</b></td><td>Move to Trash / Delete Permanently</td></tr>
          <tr><td><b>Q</b> / <b>Ctrl+Q</b></td><td>Quit</td></tr>
        </table>
    )")
	                     .arg(QApplication::applicationVersion()));

	auto * buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
	connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::accept);

	auto * vbox = new QVBoxLayout(&dlg);
	vbox->addWidget(browser);
	vbox->addWidget(buttons);
	dlg.exec();
}

void MainWindow::showAboutDialog()
{
	QMessageBox::about(this, tr("About Clona"),
	                   tr("<h3>Clona %1</h3>"
	                      "<p>Color-managed wide-gamut photo browser &amp; viewer for Wayland.</p>"
	                      "<p><b>Pipeline:</b> Vulkan + libplacebo + <code>wp_color_management_v1</code> + "
	                      "GPU ICC 3D LUT + ISO 21496-1 gain maps + Exiv2.</p>"
	                      "<p>Licensed under the Artistic License 2.0 (Artistic-2.0).</p>")
	                       .arg(QApplication::applicationVersion()));
}

void MainWindow::toggleFullscreen()
{
	if (isFullScreen())
	{
		exitFullscreen();
	}
	else
	{
		menuBar()->hide();
		statusBar()->hide();
		showFullScreen();
	}
}

void MainWindow::exitFullscreen()
{
	if (!isFullScreen())
		return;
	menuBar()->show();
	statusBar()->show();
	showNormal();
}

void MainWindow::updateStatus()
{
	setWindowTitle(m_canvas->currentWindowTitle());
	statusBar()->showMessage(m_canvas->currentStatusText());
}

} // namespace clona
