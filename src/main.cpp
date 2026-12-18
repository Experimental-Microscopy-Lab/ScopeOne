#include <QApplication>
#include <QCommandLineParser>
#include <QDebug>
#include <QDir>
#include <QSettings>
#include <QIcon>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <algorithm>
#include <memory>
#include "AppVersion.h"
#include "scopeone/LocalApiServer.h"
#include "scopeone/Log.h"
#include "scopeone/ScopeOneCore.h"
#include "Appearance.h"
#include "MainWindow.h"

#ifdef Q_OS_UNIX
#include <QSocketNotifier>
#include <csignal>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace
{
#ifdef Q_OS_UNIX
    int g_signalSockets[2];

    // Only writes a byte, as nothing else is safe in a signal handler; the event loop reads it
    void handleSignal(int)
    {
        const char byte = 1;
        const ssize_t written = ::write(g_signalSockets[0], &byte, 1);
        (void)written;
    }

    // SIGINT, SIGTERM and SIGHUP end the event loop, and main then shuts Core down as on closing the
    // window. A second signal during the shutdown ends the process at once.
    void quitOnSignals(QCoreApplication& app)
    {
        ::socketpair(AF_UNIX, SOCK_STREAM, 0, g_signalSockets);
        for (const int fd : g_signalSockets)
        {
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
        auto* notifier = new QSocketNotifier(g_signalSockets[1], QSocketNotifier::Read, &app);
        QObject::connect(notifier, &QSocketNotifier::activated, &app, [notifier]()
        {
            notifier->setEnabled(false);
            QCoreApplication::quit();
        });
        struct sigaction action{};
        action.sa_handler = handleSignal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART | SA_RESETHAND;
        sigaction(SIGINT, &action, nullptr);
        sigaction(SIGTERM, &action, nullptr);
        sigaction(SIGHUP, &action, nullptr);
    }
#endif
}

int main(int argc, char *argv[])
{
    // The mode decides the kind of application object, so it is read before Qt parses the rest
    const bool headless = std::any_of(argv + 1, argv + argc,
                                      [](const char* argument) { return qstrcmp(argument, "--headless") == 0; });
    std::unique_ptr<QCoreApplication> app;
    if (headless)
    {
        app = std::make_unique<QCoreApplication>(argc, argv);
    }
    else
    {
        QSurfaceFormat format;
        // macOS supports OpenGL only up to 4.1, and ScopeOne currently uses no features introduced after 4.1
        format.setVersion(4, 1);
        format.setProfile(QSurfaceFormat::CoreProfile);
        format.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
        format.setDepthBufferSize(24);
        QSurfaceFormat::setDefaultFormat(format);
        app = std::make_unique<QApplication>(argc, argv);
    }
    QCoreApplication::setApplicationName(QStringLiteral(SCOPEONE_APP_NAME));
    QCoreApplication::setApplicationVersion(QStringLiteral(SCOPEONE_APP_VERSION_STRING));

    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption({QStringLiteral("headless"),
                      QStringLiteral("Run Core and the Local API without a window.")});
    const QCommandLineOption configOption(QStringLiteral("config"),
                                          QStringLiteral("Load the hardware configuration <path> at start."),
                                          QStringLiteral("path"));
    parser.addOption(configOption);
    const QCommandLineOption apiAccessOption(
        QStringLiteral("api-access"),
        QStringLiteral("What Local API clients may do: observe, acquire or configure. Without it, the choice "
                       "of the Settings dialog, or acquire."),
        QStringLiteral("access"));
    parser.addOption(apiAccessOption);
    parser.process(*app);
    const QString apiAccess = parser.isSet(apiAccessOption)
                                  ? parser.value(apiAccessOption)
                                  : QSettings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"))
                                        .value(QStringLiteral("LocalApi/Access"), QStringLiteral("acquire")).toString();
    const auto access = scopeone::core::LocalApiServer::accessFromName(apiAccess);
    if (!access)
    {
        qCritical().noquote() << QStringLiteral("Unknown Local API access %1; use observe, acquire or configure").arg(apiAccess);
        return 2;
    }

    if (!headless)
    {
        QApplication::setStyle(QStringLiteral("Fusion"));
        scopeone::ui::applyStoredAppearance();
        QApplication::setWindowIcon(QIcon(":/Scopeone_Icon.svg"));
    }
    scopeone::core::Log::install(
        QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)).filePath(QStringLiteral("logs")));

    auto scopeOneCore = std::make_unique<scopeone::core::ScopeOneCore>();
    scopeone::core::LocalApiServer localApiServer(scopeOneCore.get());
    localApiServer.setAccess(*access);
    std::unique_ptr<scopeone::ui::MainWindow> window;
    if (!headless)
    {
        window = std::make_unique<scopeone::ui::MainWindow>(scopeOneCore.get(), &localApiServer);
        window->show();
    }
#ifdef Q_OS_UNIX
    else
    {
        quitOnSignals(*app);
    }
#endif
    if (parser.isSet(configOption))
    {
        // The configuration given on the command line is not an operation of the window
        const scopeone::core::ScopeOneCore::ActionScope startupScope;
        const bool loaded = scopeOneCore->loadConfiguration(parser.value(configOption));
        if (!loaded)
        {
            qWarning().noquote() << scopeOneCore->configurationError();
        }
        // Left out of the action log, which then did not tell what configuration the session ran
        scopeOneCore->logAction(QStringLiteral("core"), QStringLiteral("load_config"),
                                {{QStringLiteral("configPath"), parser.value(configOption)}},
                                loaded, loaded ? QString() : scopeOneCore->configurationError());
    }
    return app->exec();
}
