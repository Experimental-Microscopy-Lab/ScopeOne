#include <QApplication>
#include <QDir>
#include <QIcon>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <memory>
#include "AppVersion.h"
#include "scopeone/LocalApiServer.h"
#include "scopeone/Log.h"
#include "scopeone/ScopeOneCore.h"
#include "Appearance.h"
#include "MainWindow.h"

int main(int argc, char *argv[])
{
    QSurfaceFormat format;
    // macOS supports OpenGL only up to 4.1, and ScopeOne currently uses no features introduced after 4.1
    format.setVersion(4, 1);
    format.setProfile(QSurfaceFormat::CoreProfile);
    format.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
    format.setDepthBufferSize(24);
    QSurfaceFormat::setDefaultFormat(format);

    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral(SCOPEONE_APP_NAME));
    QCoreApplication::setApplicationVersion(QStringLiteral(SCOPEONE_APP_VERSION_STRING));
    app.setStyle(QStringLiteral("Fusion"));
    scopeone::ui::applyStoredAppearance();
    app.setWindowIcon(QIcon(":/Scopeone_Icon.svg"));
    scopeone::core::Log::install(
        QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)).filePath(QStringLiteral("logs")));

    auto scopeOneCore = std::make_unique<scopeone::core::ScopeOneCore>();
    scopeone::core::LocalApiServer localApiServer(scopeOneCore.get());
    scopeone::ui::MainWindow window(scopeOneCore.get(), &localApiServer);
    window.show();
    return app.exec();
}
