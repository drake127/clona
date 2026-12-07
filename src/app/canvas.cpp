#include "canvas.h"

#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <qpa/qplatformnativeinterface.h>
#include <QPlatformSurfaceEvent>
#include <QPointer>
#include <QWheelEvent>

#include <algorithm>
#include <exception>
#include <new>
#include <print>
#include <unordered_set>

namespace clona
{

using namespace core;
using namespace render;

namespace
{

constexpr float kMinZoom = 0.1f;
constexpr float kMaxZoom = 32.0f;
constexpr float kWheelZoomStep = 1.15f;
constexpr float kAutoNearestThreshold = 4.0f;
constexpr int kCellGapPx = 4;
constexpr float kBrowseCellPaddingPx = 6.0f;
constexpr float kScrollAnimDurationMs = 240.0f; // Smooth ease-out slide when navigating with keys/wheel.

} // namespace

Canvas::Canvas(QWindow * parent) : QWindow(parent)
{
	setSurfaceType(QSurface::VulkanSurface);
	connect(&m_dirWatcher, &QFileSystemWatcher::directoryChanged, this, &Canvas::onDirectoryChanged);
}

Canvas::~Canvas()
{
	releaseRenderer();
	// The images go before the device they are on, including those posted by uploads that just finished.
	m_items.clear();
	QCoreApplication::removePostedEvents(this);
}

// -----------------------------------------------------------------------------
// Gallery, view mode, and Browse tile-size configuration
// -----------------------------------------------------------------------------

void Canvas::setFiles(std::vector<QString> files, int startIndex)
{
	m_files = std::move(files);
	m_index = m_files.empty() ? 0 : std::clamp(startIndex, 0, static_cast<int>(m_files.size()) - 1);
	m_scrollY = m_scrollFrom = m_scrollTarget = 0.0f;
	m_scrollAnimating = false;
	resetView();
	updateDirectoryWatcher();
	syncVisibleItems();
	// Snap scroll to active photo on initial directory load.
	if (m_viewMode == ViewMode::Browse)
	{
		const auto [reqW, reqH] = desiredPhysicalSize();
		m_scrollY = m_scrollTarget = m_layout.targetScrollForIndex(m_index, 0.0f, reqH);
		syncVisibleItems();
	}
	scheduleRender();
}

void Canvas::setViewMode(ViewMode mode)
{
	if (m_viewMode == mode)
		return;
	m_viewMode = mode;
	m_scrollAnimating = false;
	resetView();
	syncVisibleItems();
	if (m_viewMode == ViewMode::Browse)
	{
		const auto [reqW, reqH] = desiredPhysicalSize();
		m_scrollY = m_scrollTarget = m_layout.targetScrollForIndex(m_index, m_scrollY, reqH);
		syncVisibleItems();
	}
	emit viewModeChanged(m_viewMode);
	scheduleRender();
}

void Canvas::toggleBrowseMode()
{
	setViewMode(m_viewMode == ViewMode::Browse ? ViewMode::Single : ViewMode::Browse);
}

void Canvas::setBrowseTileSize(int logicalPx)
{
	const int clamped = std::clamp(logicalPx, kMinTileSize, kMaxTileSize);
	if (m_browseTileSize == clamped)
		return;
	m_browseTileSize = clamped;
	emit browseTileSizeChanged(m_browseTileSize);
	if (m_viewMode == ViewMode::Browse)
	{
		m_scrollAnimating = false;
		syncVisibleItems();
		const auto [reqW, reqH] = desiredPhysicalSize();
		m_scrollY = m_scrollTarget = m_layout.targetScrollForIndex(m_index, m_scrollY, reqH);
		syncVisibleItems();
		scheduleRender();
	}
}

void Canvas::setScrollY(int physicalPx)
{
	if (m_viewMode != ViewMode::Browse)
		return;
	m_scrollAnimating = false;
	const float clamped = std::clamp(static_cast<float>(physicalPx), 0.0f, m_layout.maxScrollY);
	if (qFuzzyCompare(clamped + 1.0f, m_scrollY + 1.0f))
		return;
	m_scrollY = m_scrollTarget = clamped;
	syncVisibleItems();
	scheduleRender();
}

void Canvas::setGamutOverlay(bool enabled)
{
	if (m_gamutOverlay == enabled)
		return;
	m_gamutOverlay = enabled;
	emit gamutOverlayChanged(m_gamutOverlay);
	emit statusChanged();
	scheduleRender();
}

void Canvas::toggleGamutOverlay()
{
	setGamutOverlay(!m_gamutOverlay);
}

void Canvas::setUltraHdrEnabled(bool enabled)
{
	if (m_ultraHdrEnabled == enabled)
		return;
	m_ultraHdrEnabled = enabled;
	emit ultraHdrChanged(m_ultraHdrEnabled);
	emit statusChanged();
	scheduleRender();
}

void Canvas::startScrollAnimation(float targetScrollY)
{
	const float clamped = std::clamp(targetScrollY, 0.0f, m_layout.maxScrollY);
	if (std::abs(clamped - m_scrollY) < 1.0f)
	{
		m_scrollY = m_scrollTarget = clamped;
		m_scrollAnimating = false;
		return;
	}
	m_scrollFrom = m_scrollY;
	m_scrollTarget = clamped;
	m_scrollAnimating = true;
	m_scrollAnimTimer.restart();
	scheduleRender();
}

void Canvas::advanceScrollAnimation()
{
	if (!m_scrollAnimating)
		return;
	const float elapsed = static_cast<float>(m_scrollAnimTimer.elapsed());
	const float t = std::clamp(elapsed / kScrollAnimDurationMs, 0.0f, 1.0f);
	// Cubic ease-out: fast responsive start, smooth deceleration onto the target row.
	const float eased = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
	m_scrollY = m_scrollFrom + (m_scrollTarget - m_scrollFrom) * eased;
	if (t >= 1.0f)
	{
		m_scrollY = m_scrollTarget;
		m_scrollAnimating = false;
	}
	syncVisibleItems();
}

void Canvas::emitScrollState()
{
	if (m_viewMode != ViewMode::Browse)
	{
		emit scrollStateChanged(0, 0, 1);
		return;
	}
	const auto [reqW, reqH] = desiredPhysicalSize();
	emit scrollStateChanged(qRound(m_scrollY), qRound(m_layout.maxScrollY), std::max(reqH, 1));
}

void Canvas::setUpscaler(Upscaler mode)
{
	if (m_upscaler == mode)
		return;
	m_upscaler = mode;
	emit upscalerChanged(m_upscaler);
	emit statusChanged();
	scheduleRender();
}

void Canvas::togglePixelized()
{
	setUpscaler(m_upscaler == Upscaler::Nearest ? Upscaler::AutoNearest : Upscaler::Nearest);
}

void Canvas::setDownscaler(render::downscaler filter)
{
	if (m_downscaler == filter)
		return;
	m_downscaler = filter;
	emit statusChanged();
	scheduleRender();
}

void Canvas::resetView(ZoomMode mode)
{
	m_zoomMode = mode;
	m_zoom = 1.0f;
	m_pan = {};
}

void Canvas::resetFit()
{
	resetView(ZoomMode::Fit);
	emit statusChanged();
	scheduleRender();
}

void Canvas::setOneToOne()
{
	if (m_viewMode == ViewMode::Browse)
	{
		setViewMode(ViewMode::Single);
	}
	resetView(ZoomMode::OneToOne);
	emit statusChanged();
	scheduleRender();
}

void Canvas::zoomBy(float factor)
{
	if (m_viewMode == ViewMode::Browse)
	{
		setBrowseTileSize(qRound(m_browseTileSize * factor));
		return;
	}
	applyZoom(factor, QPointF(width() * 0.5, height() * 0.5));
}

bool Canvas::useNearestUpscale(float scale) const noexcept
{
	if (m_viewMode == ViewMode::Browse)
		return false;
	switch (m_upscaler)
	{
	case Upscaler::Nearest:
		return true;
	case Upscaler::EwaLanczosSharp:
		return false;
	case Upscaler::AutoNearest:
		return scale >= kAutoNearestThreshold;
	}
	return false;
}

float Canvas::effectiveDpr() const noexcept
{
	qreal dpr = devicePixelRatio();
	for (const QWindow * w = parent(); w; w = w->parent())
	{
		dpr = std::max(dpr, w->devicePixelRatio());
	}
	return static_cast<float>(std::max(dpr, 1.0));
}

std::pair<int, int> Canvas::desiredPhysicalSize() const noexcept
{
	const float dpr = effectiveDpr();
	return {std::max(qRound(width() * dpr), 1), std::max(qRound(height() * dpr), 1)};
}

int Canvas::desiredMaxDimBucket() const noexcept
{
	if (m_viewMode != ViewMode::Browse)
		return 0; // Full native resolution in Single & Filmstrip.
	const float physTile = m_browseTileSize * effectiveDpr();
	if (physTile <= 480.0f)
		return 512;
	if (physTile <= 960.0f)
		return 1024;
	return 2048;
}

const LayoutCell * Canvas::cellAtWidgetPos(QPointF pos) const noexcept
{
	const float dpr = effectiveDpr();
	const float px = static_cast<float>(pos.x()) * dpr;
	const float py = static_cast<float>(pos.y()) * dpr;
	for (const LayoutCell & cell : m_layout.cells)
	{
		if (cell.rect.contains(px, py))
			return &cell;
	}
	return nullptr;
}

// -----------------------------------------------------------------------------
// Rendering delegation (ViewLayout + PhotoItem pool -> render::presenter)
// -----------------------------------------------------------------------------

bool Canvas::ensureRendererReady()
{
	if (m_presenter)
		return true;
	if (m_rendererFailed || !isExposed())
		return false;

	auto * pni = QGuiApplication::platformNativeInterface();
	if (!pni)
		return false;
	auto * wlDisplay = static_cast<wl_display *>(pni->nativeResourceForIntegration("wl_display"));
	auto * wlSurface = static_cast<wl_surface *>(pni->nativeResourceForWindow("surface", this));
	if (!wlDisplay || !wlSurface)
		return false;

	m_surface.emplace(wlDisplay, wlSurface);
	if (const std::string & missing = m_surface->missingSupport(); !missing.empty())
	{
		m_surface.reset();
		m_rendererFailed = true;
		emit rendererFailed(
		    QStringLiteral("The compositor's color management (wp_color_management_v1) does not support: %1")
		        .arg(QString::fromStdString(missing)));
		return false;
	}
	m_surface->setDisplayChangedCallback(
	    [this]
	    {
		    QMetaObject::invokeMethod(
		        this,
		        [this]
		        {
			        scheduleRender();
			        emit statusChanged();
		        },
		        Qt::QueuedConnection);
	    });

	try
	{
		// The device outlives the surface: a new surface gets a new presenter on the same device.
		if (!m_device)
			m_device.emplace(WaylandSurface::vulkanExtensions());
		m_presenter.emplace(*m_device, *m_surface);
	}
	catch (const render::render_error & e)
	{
		std::println(stderr, "clona: {}", e.what());
		m_surface.reset();
		m_rendererFailed = true;
		emit rendererFailed(QString::fromUtf8(e.what()));
		return false;
	}
	return true;
}

void Canvas::startUpload(const QString & path, PhotoItem & item)
{
	item.preparingDocument = std::move(item.pendingDocument);
	const std::shared_ptr<const image_document> document = item.preparingDocument;
	item.preparing = render_image::prepare(
	    *m_device, m_uploadPool, document,
	    [this, path, document](result<std::shared_ptr<const render_image>> prepared)
	    {
		    QMetaObject::invokeMethod(
		        this, [this, path, document, prepared] { onImagePrepared(path, document, prepared); },
		        Qt::QueuedConnection);
	    },
	    path == activeFilePath() ? 20 : 10);
}

void Canvas::onImagePrepared(const QString & path, const std::shared_ptr<const image_document> & document,
                             const result<std::shared_ptr<const render_image>> & prepared)
{
	auto it = m_items.find(path);
	if (it == m_items.end() || it->second.preparingDocument != document)
		return;
	PhotoItem & item = it->second;
	item.preparingDocument.reset();
	item.preparing = {};
	try
	{
		if (!prepared)
			std::rethrow_exception(prepared.error());
		item.image = *prepared;
	}
	catch (const clona_error & e)
	{
		std::println(stderr, "clona: failed to show {}: {}", path.toStdString(), e.what());
		item.sourceCS = QStringLiteral("Load error");
	}
	catch (const std::bad_alloc &)
	{
		std::println(stderr, "clona: failed to show {}: out of GPU memory", path.toStdString());
		item.sourceCS = QStringLiteral("Load error");
	}
	emit statusChanged();
	scheduleRender();
}

// Releases everything built on the native surface; the images stay on the device. The next expose creates the
// surface and the presenter again.
void Canvas::releaseRenderer()
{
	m_presenter.reset();
	m_surface.reset();
}

void Canvas::scheduleRender()
{
	if (!isExposed() || m_renderScheduled)
		return;
	m_renderScheduled = true;
	requestUpdate();
}

void Canvas::exposeEvent(QExposeEvent * /*e*/)
{
	if (isExposed())
	{
		syncVisibleItems();
		renderFrame();
	}
}

void Canvas::resizeEvent(QResizeEvent * /*e*/)
{
	syncVisibleItems();
	scheduleRender();
}

bool Canvas::event(QEvent * e)
{
	if (e->type() == QEvent::UpdateRequest)
	{
		m_renderScheduled = false;
		if (isExposed())
			renderFrame();
		return true;
	}
	// The Vulkan swapchain and the color management objects must go before the wl_surface they are built on.
	// QWindowContainer destroys the native window before deleting the Canvas, so ~Canvas would be too late.
	if (e->type() == QEvent::PlatformSurface &&
	    static_cast<QPlatformSurfaceEvent *>(e)->surfaceEventType() == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
	{
		releaseRenderer();
	}
	const bool handled = QWindow::event(e);
	if (e->type() == QEvent::DevicePixelRatioChange)
	{
		syncVisibleItems();
		scheduleRender();
	}
	return handled;
}

void Canvas::renderFrame()
{
	if (!ensureRendererReady())
		return;

	if (m_scrollAnimating)
	{
		advanceScrollAnimation();
	}

	const auto [reqW, reqH] = desiredPhysicalSize();
	const bool isBrowse = (m_viewMode == ViewMode::Browse);
	const bool oneToOne = (!isBrowse && m_zoomMode == ZoomMode::OneToOne);
	const float zoom = isBrowse ? 1.0f : m_zoom;
	const QVector2D pan = isBrowse ? QVector2D{} : m_pan;
	const float pad = isBrowse ? kBrowseCellPaddingPx : 0.0f;

	highlight_rect highlight{};
	std::vector<tile_draw> draws;
	draws.reserve(m_layout.cells.size());

	for (const LayoutCell & cell : m_layout.cells)
	{
		if (cell.isActive && m_layout.cells.size() > 1)
		{
			const float hy0 = std::max(cell.rect.y, 0.0f);
			const float hy1 = std::min(cell.rect.y + cell.rect.h, static_cast<float>(reqH));
			if (hy1 > hy0)
			{
				highlight = {true, cell.rect.x, hy0, cell.rect.w, hy1 - hy0};
			}
		}
		if (cell.fileIndex < 0 || cell.fileIndex >= static_cast<int>(m_files.size()))
			continue;

		auto it = m_items.find(m_files[cell.fileIndex]);
		if (it == m_items.end())
			continue;
		PhotoItem & item = it->second;

		if (item.pendingDocument)
			startUpload(it->first, item);
		const float scale = item.effectiveScale(cell.rect, oneToOne, zoom);
		const bool applyGm = (m_ultraHdrEnabled && item.maxDimBucket == 0);
		if (auto td =
		        item.buildTileDraw(cell.rect, reqW, reqH, oneToOne, zoom, pan, useNearestUpscale(scale), pad, applyGm))
		{
			draws.push_back(*td);
		}
	}

	m_surface->setSize({reqW, reqH});
	frame_metrics metrics{};
	if (m_presenter->render(draws, {m_downscaler, m_gamutOverlay, highlight}, metrics))
	{
		m_metrics = metrics;
		if (metrics.changed)
		{
			QMetaObject::invokeMethod(this, &Canvas::statusChanged, Qt::QueuedConnection);
		}
	}

	// Keep vsync animation ticking until the smooth slide finishes.
	if (m_scrollAnimating)
	{
		scheduleRender();
	}
}

// -----------------------------------------------------------------------------
// Zoom, pan, and 2D Browse input handling
// -----------------------------------------------------------------------------

void Canvas::applyZoom(float factor, QPointF anchorWidgetPos)
{
	const float newZoom = std::clamp(m_zoom * factor, kMinZoom, kMaxZoom);
	const float actualFactor = newZoom / m_zoom;
	if (qFuzzyCompare(actualFactor, 1.0f))
		return;

	const float dpr = effectiveDpr();
	const LayoutCell * cell = cellAtWidgetPos(anchorWidgetPos);
	const CellRect rect = cell ? cell->rect
	                           : CellRect{0.0f, 0.0f, static_cast<float>(std::max(m_metrics.fb_width, 1)),
	                                      static_cast<float>(std::max(m_metrics.fb_height, 1))};

	const float localX = std::clamp(static_cast<float>(anchorWidgetPos.x()) * dpr - rect.x, 0.0f, rect.w);
	const float localY = std::clamp(static_cast<float>(anchorWidgetPos.y()) * dpr - rect.y, 0.0f, rect.h);
	const QVector2D cursorNdc(2.0f * localX / std::max(rect.w, 1.0f) - 1.0f,
	                          1.0f - 2.0f * localY / std::max(rect.h, 1.0f));

	m_pan = cursorNdc + (m_pan - cursorNdc) * actualFactor;
	m_zoom = newZoom;

	emit statusChanged();
	scheduleRender();
}

void Canvas::wheelEvent(QWheelEvent * e)
{
	const int dy = e->angleDelta().y();
	if (dy == 0)
		return;

	if (m_viewMode == ViewMode::Browse)
	{
		if (e->modifiers().testFlag(Qt::ControlModifier))
		{
			setBrowseTileSize(m_browseTileSize + (dy > 0 ? 40 : -40));
		}
		else
		{
			const float base = m_scrollAnimating ? m_scrollTarget : m_scrollY;
			const float step = std::max(m_layout.rowStride, 120.0f);
			startScrollAnimation(base + (dy > 0 ? -step : step));
		}
		return;
	}

	const float factor = (dy > 0) ? kWheelZoomStep : (1.0f / kWheelZoomStep);
	applyZoom(factor, e->position());
}

void Canvas::mouseDoubleClickEvent(QMouseEvent * e)
{
	if (e->button() != Qt::LeftButton)
		return;

	if (m_viewMode == ViewMode::Browse)
	{
		if (const LayoutCell * cell = cellAtWidgetPos(e->position()); cell && cell->fileIndex >= 0)
		{
			m_index = cell->fileIndex;
			setViewMode(ViewMode::Single);
		}
		return;
	}

	if (m_zoomMode == ZoomMode::Fit)
		setOneToOne();
	else
		resetFit();
}

void Canvas::mousePressEvent(QMouseEvent * e)
{
	if (e->button() == Qt::LeftButton)
	{
		m_pressPos = e->position();
		m_lastPos = e->position();
	}
}

void Canvas::mouseMoveEvent(QMouseEvent * e)
{
	if (m_viewMode == ViewMode::Browse)
		return;
	if (e->buttons() & Qt::LeftButton)
	{
		const QPointF delta = e->position() - m_lastPos;
		m_lastPos = e->position();
		const int cols = std::max(m_layout.cols, 1);
		const int rows = std::max(m_layout.rows, 1);
		m_pan += QVector2D(static_cast<float>(2.0 * delta.x() * cols / std::max(width(), 1)),
		                   static_cast<float>(-2.0 * delta.y() * rows / std::max(height(), 1)));
		scheduleRender();
	}
}

void Canvas::mouseReleaseEvent(QMouseEvent * e)
{
	if (e->button() != Qt::LeftButton)
		return;
	if ((e->position() - m_pressPos).manhattanLength() >= 6.0)
		return;

	const LayoutCell * cell = cellAtWidgetPos(e->position());
	if (!cell || cell->fileIndex < 0)
		return;

	if (cell->fileIndex != m_index)
	{
		jumpTo(cell->fileIndex);
	}
}

void Canvas::keyPressEvent(QKeyEvent * e)
{
	switch (e->key())
	{
	case Qt::Key_Q:
		emit quitRequested();
		break;
	case Qt::Key_Escape:
		if (m_viewMode == ViewMode::Single)
			setViewMode(ViewMode::Browse);
		else
			emit exitFullscreenRequested();
		break;
	case Qt::Key_Return:
	case Qt::Key_Enter:
		if (m_viewMode == ViewMode::Browse && !m_files.empty())
			setViewMode(ViewMode::Single);
		break;
	case Qt::Key_Tab:
	case Qt::Key_B:
		toggleBrowseMode();
		break;
	case Qt::Key_F:
		emit fullscreenToggleRequested();
		break;
	case Qt::Key_Up:
		if (m_viewMode == ViewMode::Browse)
			stepRow(-1);
		break;
	case Qt::Key_Down:
		if (m_viewMode == ViewMode::Browse)
			stepRow(+1);
		break;
	case Qt::Key_Space:
	case Qt::Key_J:
		stepImage(+1);
		break;
	case Qt::Key_PageDown:
		stepPage(+1);
		break;
	case Qt::Key_Backspace:
	case Qt::Key_K:
		stepImage(-1);
		break;
	case Qt::Key_PageUp:
		stepPage(-1);
		break;
	case Qt::Key_Equal:
		zoomBy(1.25f);
		break;
	default:
		QWindow::keyPressEvent(e);
		break;
	}
}

// -----------------------------------------------------------------------------
// Navigation, dynamic PhotoItem pool, directory watcher, and status
// -----------------------------------------------------------------------------

void Canvas::stepImage(int delta)
{
	if (m_files.empty())
		return;
	const int n = static_cast<int>(m_files.size());
	m_index = (m_index + delta % n + n) % n;
	resetView();
	if (m_viewMode == ViewMode::Browse)
	{
		const auto [reqW, reqH] = desiredPhysicalSize();
		startScrollAnimation(
		    m_layout.targetScrollForIndex(m_index, m_scrollAnimating ? m_scrollTarget : m_scrollY, reqH));
	}
	syncVisibleItems();
	scheduleRender();
}

void Canvas::stepRow(int rowDelta)
{
	if (m_files.empty())
		return;
	const int step = rowDelta * std::max(m_layout.cols, 1);
	jumpTo(m_index + step);
}

void Canvas::stepPage(int pageDelta)
{
	if (m_files.empty())
		return;
	const int step = pageDelta * std::max(m_layout.pageSize, 1);
	jumpTo(m_index + step);
}

void Canvas::jumpTo(int idx)
{
	if (m_files.empty())
		return;
	m_index = std::clamp(idx, 0, static_cast<int>(m_files.size()) - 1);
	resetView();
	if (m_viewMode == ViewMode::Browse)
	{
		const auto [reqW, reqH] = desiredPhysicalSize();
		startScrollAnimation(
		    m_layout.targetScrollForIndex(m_index, m_scrollAnimating ? m_scrollTarget : m_scrollY, reqH));
	}
	syncVisibleItems();
	scheduleRender();
}

void Canvas::jumpToLast()
{
	if (!m_files.empty())
		jumpTo(static_cast<int>(m_files.size()) - 1);
}

void Canvas::deleteActiveFile(bool permanent)
{
	if (m_files.empty() || m_index < 0 || m_index >= static_cast<int>(m_files.size()))
		return;

	const QString path = m_files[m_index];
	const bool ok = permanent ? QFile::remove(path) : QFile::moveToTrash(path);
	std::println(stderr, "clona: {}: {}", ok ? (permanent ? "removed permanently" : "moved to trash") : "delete failed",
	             path.toStdString());
	if (!ok)
		return;

	m_cache.invalidate(path);
	if (auto it = m_items.find(path); it != m_items.end())
	{
		m_items.erase(it);
	}
	m_files.erase(m_files.begin() + m_index);
	if (m_files.empty())
	{
		m_index = 0;
	}
	else if (m_index >= static_cast<int>(m_files.size()))
	{
		m_index = static_cast<int>(m_files.size()) - 1;
	}
	syncVisibleItems();
	scheduleRender();
}

void Canvas::syncVisibleItems()
{
	const auto [reqW, reqH] = desiredPhysicalSize();
	m_layout = computeLayout(LayoutInput{
	    .mode = m_viewMode,
	    .totalFiles = static_cast<int>(m_files.size()),
	    .activeIndex = m_index,
	    .fbWidth = reqW,
	    .fbHeight = reqH,
	    .dpr = effectiveDpr(),
	    .browseTileSize = m_browseTileSize,
	    .cellGapPx = kCellGapPx,
	    .scrollY = m_scrollY,
	});
	m_scrollY = std::clamp(m_scrollY, 0.0f, m_layout.maxScrollY);
	m_scrollTarget = std::clamp(m_scrollTarget, 0.0f, m_layout.maxScrollY);

	const int targetDim = desiredMaxDimBucket();
	std::unordered_set<QString, QStringHash> needed;
	needed.reserve(m_layout.cells.size());
	for (const LayoutCell & cell : m_layout.cells)
	{
		if (cell.fileIndex >= 0 && cell.fileIndex < static_cast<int>(m_files.size()))
		{
			needed.insert(m_files[cell.fileIndex]);
		}
	}

	// Evict the images of photos that scrolled out of view.
	// Keep images whose resolution bucket changed until the new one is uploaded (eliminates black flash).
	for (auto it = m_items.begin(); it != m_items.end();)
	{
		if (!needed.contains(it->first))
		{
			it = m_items.erase(it);
		}
		else
		{
			++it;
		}
	}

	QPointer<Canvas> self(this);
	for (const LayoutCell & cell : m_layout.cells)
	{
		if (cell.fileIndex < 0 || cell.fileIndex >= static_cast<int>(m_files.size()))
			continue;
		const QString & path = m_files[cell.fileIndex];
		if (auto it = m_items.find(path); it != m_items.end() && it->second.maxDimBucket == targetDim)
		{
			continue; // Already in VRAM or loading for this exact resolution!
		}

		PhotoItem & item = m_items[path];
		item.filePath = path;
		item.maxDimBucket = targetDim;

		if (auto cached = m_cache.get(path, targetDim))
		{
			item.applyDecoded(*cached);
			continue;
		}

		item.loading = !item.image;
		if (item.loading)
			item.sourceCS = QStringLiteral("Loading...");
		const int prio = cell.isActive ? 20 : 10;
		m_cache.requestAsync(path, targetDim, prio,
		                     [self](const QString & p, int dim, auto res)
		                     {
			                     if (!self)
				                     return;
			                     QMetaObject::invokeMethod(
			                         self,
			                         [self, p, dim, r = std::move(res)]() mutable
			                         {
				                         if (self)
					                         self->onImageDecoded(p, dim, std::move(r));
			                         },
			                         Qt::QueuedConnection);
		                     });
	}

	prefetchNeighbors();
	emitScrollState();
	emit statusChanged();

	const QString curPath = activeFilePath();
	if (curPath != m_lastEmittedActivePath)
	{
		m_lastEmittedActivePath = curPath;
		emit activeFileChanged(curPath);
	}
}

void Canvas::onImageDecoded(const QString & path, int maxDim, std::expected<DecodedImage, std::string> result)
{
	auto it = m_items.find(path);
	if (it == m_items.end() || it->second.maxDimBucket != maxDim)
		return;

	PhotoItem & item = it->second;
	if (result)
	{
		item.applyDecoded(*result);
	}
	else
	{
		std::println(stderr, "clona: failed to load {}: {}", path.toStdString(), result.error());
		item.loading = false;
		item.pendingDocument.reset();
		item.preparingDocument.reset();
		item.preparing = {};
		item.image.reset();
		item.gainMapParams.reset();
		item.sourceCS = QStringLiteral("Load error");
		item.summary = {};
	}

	if (path == activeFilePath())
		emit activeFileDecoded();
	emit statusChanged();
	scheduleRender();
}

void Canvas::prefetchNeighbors()
{
	const int n = static_cast<int>(m_files.size());
	if (n <= 1 || m_layout.cells.empty())
		return;

	const int targetDim = desiredMaxDimBucket();
	if (m_viewMode == ViewMode::Browse)
	{
		// Prefetch the next grid page of lightweight previews so paging is instantaneous.
		const int nextStart = m_layout.cells.back().fileIndex + 1;
		const int end = std::min(nextStart + m_layout.pageSize, n);
		for (int idx = nextStart; idx < end; ++idx)
		{
			if (!m_cache.get(m_files[idx], targetDim))
			{
				m_cache.requestAsync(m_files[idx], targetDim, /*priority=*/-10, nullptr);
			}
		}
		return;
	}

	const std::array<int, 3> offsets =
	    (m_viewMode == ViewMode::Filmstrip) ? std::array<int, 3>{-2, +2, +3} : std::array<int, 3>{-1, +1, +2};
	for (int off : offsets)
	{
		const int idx = m_index + off;
		if (idx < 0 || idx >= n)
			continue;
		if (!m_cache.get(m_files[idx], 0))
		{
			m_cache.requestAsync(m_files[idx], 0, /*priority=*/-10, nullptr);
		}
	}
}

void Canvas::updateDirectoryWatcher()
{
	if (!m_dirWatcher.directories().isEmpty())
	{
		m_dirWatcher.removePaths(m_dirWatcher.directories());
	}
	if (!m_files.empty() && m_index < static_cast<int>(m_files.size()))
	{
		const QString dir = QFileInfo(m_files[m_index]).absolutePath();
		if (!dir.isEmpty())
			m_dirWatcher.addPath(dir);
	}
}

void Canvas::onDirectoryChanged(const QString & dirPath)
{
	const QString currentPath =
	    (!m_files.empty() && m_index < static_cast<int>(m_files.size())) ? m_files[m_index] : QString();

	auto [newFiles, unused] = buildFileList({dirPath});
	if (newFiles == m_files)
		return;

	int newIdx = 0;
	if (!currentPath.isEmpty())
	{
		if (auto it = std::ranges::find(newFiles, currentPath); it != newFiles.end())
		{
			newIdx = static_cast<int>(std::distance(newFiles.begin(), it));
		}
		else
		{
			newIdx = std::clamp(m_index, 0, std::max(static_cast<int>(newFiles.size()) - 1, 0));
		}
	}
	m_files = std::move(newFiles);
	m_index = newIdx;
	syncVisibleItems();
	scheduleRender();
}

QString Canvas::currentStatusText() const
{
	if (m_files.empty() || m_index < 0 || m_index >= static_cast<int>(m_files.size()))
	{
		return QStringLiteral("No image loaded (File -> Open...)");
	}

	const QString & path = m_files[m_index];
	const QString fname = QFileInfo(path).fileName();
	const QString outMode = (m_metrics.output.signal == output_signal::pq)
	                            ? QStringLiteral("%1-bit Vulkan BT.2100 PQ (HDR %2×)")
	                                  .arg(m_metrics.out_bits)
	                                  .arg(m_metrics.output.peak_nits / sdr_white_nits, 0, 'f', 1)
	                            : QStringLiteral("%1-bit Vulkan BT.2020 Gamma 2.2 (SDR)").arg(m_metrics.out_bits);
	const QString gamutTag = m_gamutOverlay ? QStringLiteral("  |  GAMUT OVERLAY") : QString();

	auto it = m_items.find(path);
	if (it == m_items.end() || it->second.loading)
	{
		return QStringLiteral("[%1/%2] %3  |  Loading...").arg(m_index + 1).arg(m_files.size()).arg(fname);
	}
	const PhotoItem & item = it->second;

	if (m_viewMode == ViewMode::Browse)
	{
		return QStringLiteral("[%1/%2] %3  |  Grid %4 cols  |  %5  |  %6%7")
		    .arg(m_index + 1)
		    .arg(m_files.size())
		    .arg(fname)
		    .arg(m_layout.cols)
		    .arg(item.displayColorSpace(m_ultraHdrEnabled))
		    .arg(outMode)
		    .arg(gamutTag);
	}

	CellRect activeRect{0.0f, 0.0f, static_cast<float>(m_metrics.fb_width), static_cast<float>(m_metrics.fb_height)};
	for (const LayoutCell & c : m_layout.cells)
	{
		if (c.isActive)
		{
			activeRect = c.rect;
			break;
		}
	}
	const float scale = item.effectiveScale(activeRect, m_zoomMode == ZoomMode::OneToOne, m_zoom);
	const int pct = qRound(scale * 100.0f);
	const QString upName = useNearestUpscale(scale) ? QStringLiteral("Nearest") : QStringLiteral("EWA LanczosSharp");
	const QString downName =
	    (m_downscaler == downscaler::hermite) ? QStringLiteral("Hermite") : QStringLiteral("Mitchell");

	return QStringLiteral("[%1/%2] %3  |  %4×%5  |  %6  |  %7%  |  %8 / %9  |  %10%11")
	    .arg(m_index + 1)
	    .arg(m_files.size())
	    .arg(fname)
	    .arg(item.displaySize().width)
	    .arg(item.displaySize().height)
	    .arg(item.displayColorSpace(m_ultraHdrEnabled))
	    .arg(pct)
	    .arg(upName)
	    .arg(downName)
	    .arg(outMode)
	    .arg(gamutTag);
}

QString Canvas::activeFilePath() const
{
	if (!m_files.empty() && m_index >= 0 && m_index < static_cast<int>(m_files.size()))
	{
		return m_files[m_index];
	}
	return {};
}

ExifSummary Canvas::activeSummary() const
{
	const QString path = activeFilePath();
	if (const auto it = m_items.find(path); it != m_items.end() && !it->second.summary.fileName.isEmpty())
		return it->second.summary;
	ExifSummary summary;
	summary.fileName = QFileInfo(path).fileName();
	return summary;
}

QString Canvas::currentWindowTitle() const
{
	if (m_files.empty() || m_index < 0 || m_index >= static_cast<int>(m_files.size()))
	{
		return QStringLiteral("Clona");
	}
	const QString fname = QFileInfo(m_files[m_index]).fileName();
	return QStringLiteral("[%1/%2] %3 — Clona").arg(m_index + 1).arg(m_files.size()).arg(fname);
}

QString Canvas::currentDirectory() const
{
	if (!m_files.empty() && m_index < static_cast<int>(m_files.size()))
	{
		return QFileInfo(m_files[m_index]).absolutePath();
	}
	return QDir::homePath();
}

} // namespace clona
