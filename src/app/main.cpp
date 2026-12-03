#include "main_window.h"

#include <QApplication>
#include <QColorSpace>
#include <QCommandLineParser>
#include <QIcon>
#include <QImage>
#include <QPainter>
#include <QPixmap>
#include <QStandardPaths>
#include <QSvgRenderer>

namespace
{

/// Renders the embedded clona.svg into multi-size Display P3 QPixmaps for Wayland xdg-toplevel-icon-v1.
QIcon loadDisplayP3AppIcon()
{
	QSvgRenderer svg(QStringLiteral(":/icons/clona.svg"));
	if (!svg.isValid()) return QIcon(QStringLiteral(":/icons/clona.svg"));

	QIcon icon;
	for (int sz : {16, 24, 32, 48, 64, 128})
	{
		QImage img(sz, sz, QImage::Format_RGBA64);
		img.setColorSpace(QColorSpace(QColorSpace::DisplayP3));
		img.fill(Qt::transparent);
		QPainter p(&img);
		svg.render(&p);
		p.end();
		icon.addPixmap(QPixmap::fromImage(img));
	}
	return icon;
}

} // namespace

int main(int argc, char ** argv)
{
	// Force native Wayland backend (unless overridden by environment) and fractional HiDPI for Qt UI.
	if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
	{
		qputenv("QT_QPA_PLATFORM", "wayland");
	}
	QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);

	QApplication app(argc, argv);
	app.setApplicationName(QStringLiteral("clona"));
	app.setApplicationDisplayName(QStringLiteral("Clona"));
	app.setApplicationVersion(QStringLiteral(CLONA_VERSION));
	app.setWindowIcon(loadDisplayP3AppIcon());

	// Only advertise desktopFileName when clona.desktop is installed, avoiding xdg-desktop-portal
	// "App info not found for 'clona'" errors when running directly from a local build directory.
	if (!QStandardPaths::locate(QStandardPaths::ApplicationsLocation, QStringLiteral("clona.desktop")).isEmpty())
	{
		app.setDesktopFileName(QStringLiteral("clona"));
	}

	QCommandLineParser parser;
	parser.setApplicationDescription(
	    QStringLiteral("Wayland Vulkan/libplacebo FP16 linear scRGB wide-gamut image browser & viewer."));
	parser.addHelpOption();
	parser.addVersionOption();
	parser.addPositionalArgument(QStringLiteral("paths"), QStringLiteral("Image file(s) or directory to open."),
	                             QStringLiteral("[paths...]"));
	parser.process(app);

	clona::MainWindow win(parser.positionalArguments());
	win.show();
	return app.exec();
}
