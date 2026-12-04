#include "main_window.h"

#include <QApplication>
#include <QColorSpace>
#include <QCommandLineParser>
#include <QIcon>
#include <QImage>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QStandardPaths>
#include <QSvgRenderer>

#include <cstdlib>
#include <print>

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
	// Prefer the native Wayland backend (unless overridden by environment) and fractional HiDPI for Qt UI.
	// The xcb fallback only exists so that outside a Wayland session we can report the missing requirement
	// below instead of Qt aborting because no Wayland platform plugin could connect.
	if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
	{
		qputenv("QT_QPA_PLATFORM", "wayland;xcb");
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

	// The canvas renders through Vulkan on a Wayland surface tagged via wp_color_management_v1; there is no
	// other output path (X11 would leave the canvas permanently black).
	if (!QGuiApplication::platformName().startsWith(QLatin1StringView("wayland")))
	{
		const QString msg = QCoreApplication::translate("main", "Clona requires a Wayland session with color "
		                                                        "management (wp_color_management_v1).\n"
		                                                        "The Qt platform \"%1\" is not supported.")
		                        .arg(QGuiApplication::platformName());
		std::println(stderr, "clona: {}", msg.toStdString());
		QMessageBox::critical(nullptr, QStringLiteral("Clona"), msg);
		return EXIT_FAILURE;
	}

	clona::MainWindow win(parser.positionalArguments());
	win.show();
	return app.exec();
}
