#pragma once

#include "device.h"
#include "image_loader.h"
#include "photo_item.h"
#include "presenter.h"
#include "render_image.h"
#include "thread_pool.h"
#include "tile.h"
#include "types.h"
#include "view_layout.h"
#include "wayland_surface.h"

#include <QElapsedTimer>
#include <QFileSystemWatcher>
#include <QPointF>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVector2D>
#include <QWindow>

#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace clona
{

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
	void setUpscaler(render::upscaler mode);
	void togglePixelized();
	[[nodiscard]] render::upscaler upscaler() const noexcept { return m_view.upscaler; }
	void setDownscaler(render::downscaler filter);
	[[nodiscard]] render::downscaler downscaler() const noexcept { return m_view.downscaler; }
	void setGamutOverlay(bool enabled);
	void toggleGamutOverlay();
	[[nodiscard]] bool gamutOverlay() const noexcept { return m_view.filter == render::filter::gamut; }
	void setUltraHdrEnabled(bool enabled);
	[[nodiscard]] bool ultraHdrEnabled() const noexcept { return m_view.gain_map; }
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
	void upscalerChanged(render::upscaler mode);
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

	void startCreatingDevice(const std::optional<render::drm_device> & primary);
	void onDeviceCreated(const core::result<std::shared_ptr<render::device>> & created);
	bool ensureRendererReady();
	void releaseRenderer();
	void applyDecoded(const QString & path, PhotoItem & item, const DecodedImage & decoded);
	void startUpload(const QString & path, PhotoItem & item);
	void onImagePrepared(const QString & path, const std::shared_ptr<const core::image_document> & document,
	                     const core::result<std::shared_ptr<const render::render_image>> & prepared);
	void renderFrame();
	void scheduleRender();
	void syncVisibleItems();
	void onImageDecoded(const QString & path, const DecodeRegion & region, const DecodeResult & result);
	void prefetchNeighbors();
	void updateDirectoryWatcher();
	void onDirectoryChanged(const QString & dirPath);
	void watchShownFiles();
	void onFileChanged(const QString & path);
	void reloadChangedFiles();
	void resetView(render::scale_mode mode = render::scale_mode::fit);
	void startScrollAnimation(float targetScrollY);
	void advanceScrollAnimation();
	void emitScrollState();

	[[nodiscard]] float effectiveDpr() const noexcept;
	[[nodiscard]] std::pair<int, int> desiredPhysicalSize() const noexcept;
	[[nodiscard]] DecodeRegion desiredRegion() const noexcept;
	[[nodiscard]] const PhotoItem * itemAt(const LayoutCell & cell) const;
	[[nodiscard]] render::tile tileFor(const LayoutCell & cell, const PhotoItem & item) const;
	[[nodiscard]] const LayoutCell * cellAtWidgetPos(QPointF pos) const noexcept;
	void applyZoom(float factor, QPointF anchorWidgetPos);

	std::vector<QString> m_files;
	int m_index = 0;
	ViewMode m_viewMode = ViewMode::Single;
	int m_browseTileSize = kDefaultTileSize;

	std::shared_ptr<render::device> m_device; ///< Only the canvas owns it; its images and presenter keep it too.
	core::thread_pool m_pool;                 ///< Decodes, uploads and creates the device.
	core::task m_creatingDevice;
	ImageCache m_cache{m_pool};
	std::optional<WaylandSurface> m_surface;
	std::optional<render::presenter> m_presenter; ///< Destroyed before the surface it presents to.
	bool m_rendererFailed = false;
	QFileSystemWatcher m_dirWatcher;
	QFileSystemWatcher m_fileWatcher; ///< The files of m_items, to reload them when they change.
	QSet<QString> m_changedFiles;
	QTimer m_reloadTimer; ///< Waits until a file has been written completely.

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

	render::tile_view m_view; ///< Of all tiles; Browse shows whole images, smoothly.
	QPointF m_pressPos;
	QPointF m_lastPos;
};

} // namespace clona
