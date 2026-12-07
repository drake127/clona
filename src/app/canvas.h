#pragma once

#include "device.h"
#include "image_loader.h"
#include "photo_item.h"
#include "presenter.h"
#include "render_image.h"
#include "thread_pool.h"
#include "types.h"
#include "view_layout.h"
#include "wayland_surface.h"

#include <QElapsedTimer>
#include <QFileSystemWatcher>
#include <QPointF>
#include <QString>
#include <QVector2D>
#include <QWindow>

#include <optional>
#include <unordered_map>
#include <vector>

namespace clona
{

/// Selectable upscaling mode (supports raw pixel inspection via nearest-neighbor).
enum class Upscaler
{
	AutoNearest,     ///< EWA LanczosSharp below 400%, automatically switches to Nearest at >= 400%.
	EwaLanczosSharp, ///< Always smooth EWA LanczosSharp.
	Nearest,         ///< Always pixelized nearest-neighbor (1 texel = sharp crisp block).
};

/// Qt QWindow uniting ViewLayout (geometry), PhotoItem pool (entities), ImageCache (async I/O),
/// and render::presenter (GPU presentation) into a Gwenview-style wide-gamut photo browser & viewer.
class Canvas : public QWindow
{
	Q_OBJECT

public:
	static constexpr int kMinTileSize = 140;
	static constexpr int kMaxTileSize = 840;
	static constexpr int kDefaultTileSize = 320;

	explicit Canvas(QWindow * parent = nullptr);
	~Canvas() override;

	// Navigation & file state
	void setFiles(std::vector<QString> files, int startIndex);
	void stepImage(int delta);
	void stepRow(int rowDelta);
	void stepPage(int pageDelta);
	void jumpTo(int idx);
	void jumpToLast();
	void deleteActiveFile(bool permanent);

	// View mode, Browse tile-size, and scaling configuration
	void setViewMode(ViewMode mode);
	void toggleBrowseMode();
	[[nodiscard]] ViewMode viewMode() const noexcept { return m_viewMode; }
	void setBrowseTileSize(int logicalPx);
	[[nodiscard]] int browseTileSize() const noexcept { return m_browseTileSize; }
	void setScrollY(int physicalPx);
	void setUpscaler(Upscaler mode);
	void togglePixelized();
	[[nodiscard]] Upscaler upscaler() const noexcept { return m_upscaler; }
	void setDownscaler(render::downscaler filter);
	[[nodiscard]] render::downscaler downscaler() const noexcept { return m_downscaler; }
	void setGamutOverlay(bool enabled);
	void toggleGamutOverlay();
	[[nodiscard]] bool gamutOverlay() const noexcept { return m_gamutOverlay; }
	void setUltraHdrEnabled(bool enabled);
	[[nodiscard]] bool ultraHdrEnabled() const noexcept { return m_ultraHdrEnabled; }
	void resetFit();
	void setOneToOne();
	void zoomBy(float factor);

	// UI metadata helpers
	[[nodiscard]] QString currentStatusText() const;
	[[nodiscard]] QString currentWindowTitle() const;
	[[nodiscard]] QString currentDirectory() const;
	[[nodiscard]] QString activeFilePath() const;
	/// What the EXIF panel shows for the active file; only its name until the file is decoded.
	[[nodiscard]] ExifSummary activeSummary() const;

signals:
	/// Emitted once when the renderer cannot be initialized; @p reason is meant for the user.
	void rendererFailed(const QString & reason);
	void statusChanged();
	void activeFileChanged(const QString & path);
	/// Emitted when the active file has been decoded, so that activeSummary() describes it.
	void activeFileDecoded();
	void viewModeChanged(ViewMode mode);
	void browseTileSizeChanged(int logicalPx);
	void scrollStateChanged(int value, int maximum, int pageStep);
	void upscalerChanged(Upscaler mode);
	void gamutOverlayChanged(bool enabled);
	void ultraHdrChanged(bool enabled);
	void fullscreenToggleRequested();
	void exitFullscreenRequested();
	void quitRequested();

protected:
	void exposeEvent(QExposeEvent * e) override;
	void resizeEvent(QResizeEvent * e) override;
	bool event(QEvent * e) override;
	void wheelEvent(QWheelEvent * e) override;
	void mouseDoubleClickEvent(QMouseEvent * e) override;
	void mousePressEvent(QMouseEvent * e) override;
	void mouseMoveEvent(QMouseEvent * e) override;
	void mouseReleaseEvent(QMouseEvent * e) override;
	void keyPressEvent(QKeyEvent * e) override;

private:
	struct QStringHash
	{
		size_t operator()(const QString & s) const noexcept { return qHash(s); }
	};

	enum class ZoomMode
	{
		Fit,
		OneToOne
	};

	bool ensureRendererReady();
	void releaseRenderer();
	void startUpload(const QString & path, PhotoItem & item);
	void onImagePrepared(const QString & path, const std::shared_ptr<const core::image_document> & document,
	                     const core::result<std::shared_ptr<const render::render_image>> & prepared);
	void renderFrame();
	void scheduleRender();
	void syncVisibleItems();
	void onImageDecoded(const QString & path, int maxDim, std::expected<DecodedImage, std::string> result);
	void prefetchNeighbors();
	void updateDirectoryWatcher();
	void onDirectoryChanged(const QString & dirPath);
	void resetView(ZoomMode mode = ZoomMode::Fit);
	void startScrollAnimation(float targetScrollY);
	void advanceScrollAnimation();
	void emitScrollState();

	[[nodiscard]] float effectiveDpr() const noexcept;
	[[nodiscard]] std::pair<int, int> desiredPhysicalSize() const noexcept;
	[[nodiscard]] int desiredMaxDimBucket() const noexcept;
	[[nodiscard]] bool useNearestUpscale(float scale) const noexcept;
	[[nodiscard]] const LayoutCell * cellAtWidgetPos(QPointF pos) const noexcept;
	void applyZoom(float factor, QPointF anchorWidgetPos);

	std::vector<QString> m_files;
	int m_index = 0;
	ViewMode m_viewMode = ViewMode::Single;
	int m_browseTileSize = kDefaultTileSize;
	Upscaler m_upscaler = Upscaler::AutoNearest;
	render::downscaler m_downscaler = render::downscaler::hermite;
	bool m_gamutOverlay = false;
	bool m_ultraHdrEnabled = true;

	ImageCache m_cache;
	// Each outlives the ones declared below it, which are built on it.
	std::optional<render::device> m_device; ///< Also has the images of m_items.
	core::thread_pool m_uploadPool{2};      ///< Uploads to m_device.
	std::optional<WaylandSurface> m_surface;
	std::optional<render::presenter> m_presenter;
	bool m_rendererFailed = false;
	QFileSystemWatcher m_dirWatcher;

	LayoutResult m_layout;
	std::unordered_map<QString, PhotoItem, QStringHash> m_items; ///< Dynamic VRAM pool of visible photos.
	QString m_lastEmittedActivePath;

	bool m_renderScheduled = false;
	render::frame_metrics m_metrics{};

	// Smooth animated vertical scroll for Browse mode (~240 ms cubic ease-out).
	float m_scrollY = 0.0f;
	float m_scrollFrom = 0.0f;
	float m_scrollTarget = 0.0f;
	bool m_scrollAnimating = false;
	QElapsedTimer m_scrollAnimTimer;

	ZoomMode m_zoomMode = ZoomMode::Fit;
	float m_zoom = 1.0f;
	QVector2D m_pan;
	QPointF m_pressPos;
	QPointF m_lastPos;
};

} // namespace clona
