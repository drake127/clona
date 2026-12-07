#include "canvas.h"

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
#include <QThread>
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
constexpr int kCellGapPx = 4;
constexpr float kBrowseCellPaddingPx = 6.0f;
constexpr float kScrollAnimDurationMs = 240.0f; // Smooth ease-out slide when navigating with keys/wheel.

/// What failed for the user, from the exception an operation failed with. Programming errors propagate.
std::string failureText(const std::exception_ptr & error)
{
	try
	{
		std::rethrow_exception(error);
	}
	catch (const clona_error & e)
	{
		return e.what();
	}
	catch (const std::bad_alloc &)
	{
		return "out of memory";
	}
}

} // namespace

Canvas::Canvas(QWindow * parent)
    : QWindow(parent), m_pool(static_cast<unsigned>(std::clamp(QThread::idealThreadCount() / 2, 2, 6)))
{
	setSurfaceType(QSurface::VulkanSurface);
	connect(&m_dirWatcher, &QFileSystemWatcher::directoryChanged, this, &Canvas::onDirectoryChanged);
	connect(&m_fileWatcher, &QFileSystemWatcher::fileChanged, this, &Canvas::onFileChanged);
	m_reloadTimer.setSingleShot(true);
	m_reloadTimer.setInterval(300);
	connect(&m_reloadTimer, &QTimer::timeout, this, &Canvas::reloadChangedFiles);
	// Emitted on a worker, so the connection is queued.
	connect(&m_cache, &ImageCache::decoded, this, &Canvas::onImageDecoded);
}

void Canvas::startCreatingDevice(const std::optional<render::drm_device> & primary)
{
	// Initializing Vulkan and loading the shader cache take a while.
	m_creatingDevice = m_pool.run(
	    [primary](std::stop_token)
	    { return std::make_shared<render::device>(WaylandSurface::vulkanExtensions(), primary); },
	    [this](result<std::shared_ptr<render::device>> created)
	    { QMetaObject::invokeMethod(this, [this, created] { onDeviceCreated(created); }, Qt::QueuedConnection); }, 30);
}

Canvas::~Canvas()
{
	m_creatingDevice.cancel();
	releaseRenderer();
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
	if (gamutOverlay() == enabled)
		return;
	m_view.filter = enabled ? render::filter::gamut : render::filter::none;
	emit gamutOverlayChanged(enabled);
	emit statusChanged();
	scheduleRender();
}

void Canvas::toggleGamutOverlay()
{
	setGamutOverlay(!gamutOverlay());
}

void Canvas::setUltraHdrEnabled(bool enabled)
{
	if (m_view.gain_map == enabled)
		return;
	m_view.gain_map = enabled;
	emit ultraHdrChanged(enabled);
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

void Canvas::setUpscaler(render::upscaler mode)
{
	if (m_view.upscaler == mode)
		return;
	m_view.upscaler = mode;
	emit upscalerChanged(m_view.upscaler);
	emit statusChanged();
	scheduleRender();
}

void Canvas::togglePixelized()
{
	setUpscaler(m_view.upscaler == render::upscaler::nearest ? render::upscaler::auto_nearest
	                                                         : render::upscaler::nearest);
}

void Canvas::setDownscaler(render::downscaler filter)
{
	if (m_view.downscaler == filter)
		return;
	m_view.downscaler = filter;
	emit statusChanged();
	scheduleRender();
}

void Canvas::resetView(scale_mode mode)
{
	m_view.mode = mode;
	m_view.zoom = 1.0f;
	m_view.center = {0.5f, 0.5f};
}

void Canvas::resetFit()
{
	resetView(scale_mode::fit);
	emit statusChanged();
	scheduleRender();
}

void Canvas::setOneToOne()
{
	if (m_viewMode == ViewMode::Browse)
	{
		setViewMode(ViewMode::Single);
	}
	resetView(scale_mode::one_to_one);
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

const PhotoItem * Canvas::itemAt(const LayoutCell & cell) const
{
	if (cell.fileIndex < 0 || cell.fileIndex >= static_cast<int>(m_files.size()))
		return nullptr;
	const auto it = m_items.find(m_files[cell.fileIndex]);
	return it != m_items.end() ? &it->second : nullptr;
}

render::tile Canvas::tileFor(const LayoutCell & cell, const PhotoItem & item) const
{
	const bool browse = (m_viewMode == ViewMode::Browse);
	const float pad = browse ? kBrowseCellPaddingPx : 0.0f;
	const CellRect & r = cell.rect;
	render::tile tile{
	    .rect = {r.x + pad, r.y + pad, r.x + pad + std::max(r.w - 2.0f * pad, 1.0f),
		         r.y + pad + std::max(r.h - 2.0f * pad, 1.0f)},
	    .image = item.image,
	    .view = m_view,
	};
	if (browse)
	{
		tile.view.mode = scale_mode::fit;
		tile.view.zoom = 1.0f;
		tile.view.center = {0.5f, 0.5f};
		tile.view.upscaler = render::upscaler::ewa_lanczos_sharp;
	}
	return tile;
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

DecodeRegion Canvas::desiredRegion() const noexcept
{
	if (m_viewMode != ViewMode::Browse)
		return std::nullopt; // Full native resolution in Single & Filmstrip.
	// Previews in a few sizes, so that resizing the tiles does not decode them again.
	const float physTile = m_browseTileSize * effectiveDpr();
	const int bucket = (physTile <= 480.0f) ? 512 : (physTile <= 960.0f) ? 1024 : 2048;
	return image_region{{bucket, bucket}};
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

void Canvas::onDeviceCreated(const result<std::shared_ptr<render::device>> & created)
{
	m_creatingDevice = {};
	if (!created)
	{
		const std::string reason = failureText(created.error());
		std::println(stderr, "clona: {}", reason);
		m_rendererFailed = true;
		emit rendererFailed(QString::fromStdString(reason));
		return;
	}
	m_device = *created;
	scheduleRender();
}

bool Canvas::ensureRendererReady()
{
	if (m_presenter)
		return true;
	if (m_rendererFailed || !isExposed())
		return false;

	if (!m_surface)
	{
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
	}

	// The device is chosen for the GPU the compositor composes on; onDeviceCreated() renders once it exists.
	if (!m_device)
	{
		if (!m_creatingDevice)
			startCreatingDevice(m_surface->primaryDevice());
		return false;
	}

	try
	{
		// The device outlives the surface: a new surface gets a new presenter on the same device.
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

void Canvas::applyDecoded(const QString & path, PhotoItem & item, const DecodedImage & decoded)
{
	item.applyDecoded(decoded);
	// Without the device yet, renderFrame() starts the upload once it is there.
	if (m_device)
		startUpload(path, item);
}

void Canvas::startUpload(const QString & path, PhotoItem & item)
{
	const std::shared_ptr<const image_document> document = item.document;
	item.uploading = render_image::prepare(
	    *m_device, m_pool, document,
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
	if (it == m_items.end() || it->second.document != document)
		return;
	PhotoItem & item = it->second;
	item.document.reset();
	item.uploading = {};
	if (prepared)
	{
		item.image = *prepared;
	}
	else
	{
		std::println(stderr, "clona: failed to show {}: {}", path.toStdString(), failureText(prepared.error()));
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

	highlight_rect highlight{};
	std::vector<render::tile> tiles;
	tiles.reserve(m_layout.cells.size());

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

		if (item.document && !item.uploading)
			startUpload(it->first, item);
		if (item.image)
			tiles.push_back(tileFor(cell, item));
	}

	m_surface->setSize({reqW, reqH});
	frame_metrics metrics{};
	if (m_presenter->render(tiles, {highlight}, metrics))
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
	const float newZoom = std::clamp(m_view.zoom * factor, kMinZoom, kMaxZoom);
	if (qFuzzyCompare(newZoom, m_view.zoom))
		return;

	// The point of the image under the anchor stays in place; all cells share the view.
	const float dpr = effectiveDpr();
	const LayoutCell * cell = cellAtWidgetPos(anchorWidgetPos);
	const PhotoItem * item = cell ? itemAt(*cell) : nullptr;
	if (item && item->image)
	{
		const render::point_f anchor{static_cast<float>(anchorWidgetPos.x()) * dpr,
		                             static_cast<float>(anchorWidgetPos.y()) * dpr};
		m_view = zoomed_at(tileFor(*cell, *item), newZoom, anchor);
	}
	else
	{
		m_view.zoom = newZoom;
	}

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

	if (m_view.mode == scale_mode::fit)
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
		const QPointF delta = (e->position() - m_lastPos) * effectiveDpr();
		m_lastPos = e->position();
		const LayoutCell * cell = cellAtWidgetPos(e->position());
		const PhotoItem * item = cell ? itemAt(*cell) : nullptr;
		if (!item || !item->image)
			return;
		m_view = panned_by(tileFor(*cell, *item), {static_cast<float>(delta.x()), static_cast<float>(delta.y())});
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

	const DecodeRegion target = desiredRegion();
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

	for (const LayoutCell & cell : m_layout.cells)
	{
		if (cell.fileIndex < 0 || cell.fileIndex >= static_cast<int>(m_files.size()))
			continue;
		const QString & path = m_files[cell.fileIndex];
		if (auto it = m_items.find(path); it != m_items.end() && it->second.region == target)
		{
			continue; // Already in VRAM or loading for this exact resolution!
		}

		PhotoItem & item = m_items[path];
		item.filePath = path;
		item.region = target;

		if (auto cached = m_cache.get(path, target))
		{
			applyDecoded(path, item, *cached);
			continue;
		}

		item.loading = !item.image;
		if (item.loading)
			item.sourceCS = QStringLiteral("Loading...");
		m_cache.request(path, target, cell.isActive ? 20 : 10);
	}

	watchShownFiles();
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

void Canvas::onImageDecoded(const QString & path, const DecodeRegion & region, const DecodeResult & result)
{
	auto it = m_items.find(path);
	if (it == m_items.end() || it->second.region != region)
		return;

	PhotoItem & item = it->second;
	if (result)
	{
		applyDecoded(path, item, *result);
	}
	else
	{
		std::println(stderr, "clona: failed to load {}: {}", path.toStdString(), failureText(result.error()));
		item.loading = false;
		item.document.reset();
		item.uploading = {};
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

	const DecodeRegion target = desiredRegion();
	if (m_viewMode == ViewMode::Browse)
	{
		// Prefetch the next grid page of lightweight previews so paging is instantaneous.
		const int nextStart = m_layout.cells.back().fileIndex + 1;
		const int end = std::min(nextStart + m_layout.pageSize, n);
		for (int idx = nextStart; idx < end; ++idx)
		{
			m_cache.request(m_files[idx], target, /*priority=*/-10);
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
		m_cache.request(m_files[idx], std::nullopt, /*priority=*/-10);
	}
}

void Canvas::watchShownFiles()
{
	const QStringList watched = m_fileWatcher.files();
	QStringList gone;
	for (const QString & path : watched)
	{
		if (!m_items.contains(path))
			gone << path;
	}
	if (!gone.isEmpty())
		m_fileWatcher.removePaths(gone);
	QStringList added;
	for (const auto & [path, item] : m_items)
	{
		if (!watched.contains(path))
			added << path;
	}
	if (!added.isEmpty())
		m_fileWatcher.addPaths(added);
}

void Canvas::onFileChanged(const QString & path)
{
	// Programs write a file in several steps; reload it once they are done.
	m_changedFiles.insert(path);
	m_reloadTimer.start();
}

void Canvas::reloadChangedFiles()
{
	for (const QString & path : std::exchange(m_changedFiles, {}))
	{
		m_cache.invalidate(path);
		// A program that saves through a new file replaces the watched one, which is no longer watched.
		m_fileWatcher.addPath(path);
		if (auto it = m_items.find(path); it != m_items.end())
			m_cache.request(path, it->second.region, path == activeFilePath() ? 20 : 10);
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
	const QString gamutTag = gamutOverlay() ? QStringLiteral("  |  GAMUT OVERLAY") : QString();
	const QString rejectedTag =
	    m_metrics.output_rejected ? QStringLiteral("  |  COMPOSITOR REJECTED THE OUTPUT FOR THIS DISPLAY") : QString();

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
		    .arg(item.displayColorSpace(m_view.gain_map))
		    .arg(outMode)
		    .arg(gamutTag + rejectedTag);
	}

	float scale = 1.0f;
	bool nearest = false;
	for (const LayoutCell & c : m_layout.cells)
	{
		if (c.isActive && item.image)
		{
			const render::tile tile = tileFor(c, item);
			scale = scale_of(tile);
			nearest = upscales_nearest(tile);
			break;
		}
	}
	const int pct = qRound(scale * 100.0f);
	const QString upName = nearest ? QStringLiteral("Nearest") : QStringLiteral("EWA LanczosSharp");
	const QString downName =
	    (m_view.downscaler == downscaler::hermite) ? QStringLiteral("Hermite") : QStringLiteral("Mitchell");

	return QStringLiteral("[%1/%2] %3  |  %4×%5  |  %6  |  %7%  |  %8 / %9  |  %10%11")
	    .arg(m_index + 1)
	    .arg(m_files.size())
	    .arg(fname)
	    .arg(item.displaySize().width)
	    .arg(item.displaySize().height)
	    .arg(item.displayColorSpace(m_view.gain_map))
	    .arg(pct)
	    .arg(upName)
	    .arg(downName)
	    .arg(outMode)
	    .arg(gamutTag + rejectedTag);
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
