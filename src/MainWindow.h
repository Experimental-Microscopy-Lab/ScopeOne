#pragma once

#include "scopeone/ScopeOneCore.h"
#include "ToolRegistry.h"

#include <QByteArray>
#include <QMainWindow>
#include <QPointer>
#include <QPoint>
#include <QString>
#include <QStringList>
#include <memory>

class QAction;
class QCloseEvent;
class QDockWidget;
class QLabel;
class QMenu;
class QProgressBar;
class QProgressDialog;
class QTimer;

namespace scopeone::ui
{
    class WelcomeOverlay;
    class UpdateChecker;
}

namespace scopeone::core
{
    class ImageSceneModel;
    class LocalApiServer;
    class ScopeOneCore;
}

namespace scopeone::ui
{
    class DevicePropertyWidget;
    class ConfigPresetWidget;
    class ImageGalleryWidget;
    class ImageWorkspace;
    class ImageProcessingWidget;
    class InspectWidget;
    class PreviewWidget;
    class ConsoleWidget;
    class DeviceControlWidget;
    class RecordingWidget;
    class MainWindow : public QMainWindow, public ToolContext
    {
        Q_OBJECT

    public:
        MainWindow(scopeone::core::ScopeOneCore* core,
                   scopeone::core::LocalApiServer* localApiServer,
                   QWidget* parent = nullptr);
        ~MainWindow() override = default;

        scopeone::core::ScopeOneCore& core() const override;
        QString currentLayerKey() const override;
        void showLayers(const QStringList& layerKeys, bool sideBySide = false) override;
        void showToolStatus(const QString& message, int timeoutMs = 5000) override;
        void presentSession(
            const std::shared_ptr<scopeone::core::RecordingSessionData>& session,
            const QString& title) override;

        // The installer to start after the window closed, empty unless the user asked for it
        QString installerToStart() const { return m_installOnExit ? m_installerPath : QString(); }

    protected:
        void closeEvent(QCloseEvent* event) override;
        void showEvent(QShowEvent* event) override;
        bool eventFilter(QObject* watched, QEvent* event) override;

    private:
        void setupUI();
        void setupSignalWiring();
        void setupStatusBar();
        void setupTools();
        void setupMenuBar();
        void setupDeviceControl();
        void setupInspect();
        void setupImageProcessing();
        void setupImageGallery();
        void setupPropertyBrowser();
        void setupRecording();

        void closeLoadConfigProgress();
        void showLivePreview();
        void updateControlTarget(const QString& target);
        void updateDockWidgetMenu();
        void rebuildWorkspacesMenu();
        void saveWorkspace();
        void restoreWindowLayout();
        void saveWindowLayout() const;
        void syncCameraState();
        void applyLoadedCameraState(const QStringList& cameraIds);
        void applyNoCameraState();
        void refreshDevicePanels(bool fromCache = false);
        void logStartupSummary();
        void openSettingsDialog();
        void openImageDialog();
        void openImages(const QStringList& filePaths);
        void connectPropertyPanels();
        void showStatusMessage(const QString& message, int timeoutMs = 0);
        // Tells about a failure where the user is looking: the status bar shows it in red until
        // something else replaces it, and a click on it opens the console, which has the full text
        void notifyError(const QString& title, const QString& message);
        void showError(const QString& title, const QString& message);
        // Asks GitHub for a newer release. A check that the user asked for always says what it
        // found, and one at startup only speaks up when there is a newer version.
        void checkForUpdates(bool userInitiated);

    private:
        enum class UpdateStage
        {
            None,
            Available,
            Downloading,
            Ready
        };

        void setupUpdates();
        void setUpdateStage(UpdateStage stage);
        // Shows the state of the update at the right of the status bar
        void refreshUpdateStatus();
        void handleUpdateLink();
        void setCursorStatus(const QString& text);
        void clearCursorStatus();
        void refreshPreviewCursorStatus();
        void schedulePreviewCursorStatusRefresh();
        void updateDimensionViewActions();
        void handlePreviewMousePosition(const QPoint& pos);
        void handleRoiDrawn(const QString& cameraId,
                            int x,
                            int y,
                            int width,
                            int height,
                            int sourceRoiX,
                            int sourceRoiY);
        void handleConfigurationLoadFinished(bool success,
                                             const scopeone::core::ScopeOneCore::LoadConfigResult& result,
                                             const QString& errorMessage);
        void handleConfigurationUnloadFinished(bool success,
                                               const QString& errorMessage);
        void handleCloseSaveFinished(
            const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session);
        void showSaveResult(const scopeone::core::ScopeOneCore::RecordingSessionData& session);
        void loadConfigurationFromDialog();
        void openHardwareConfiguration(bool roles = false);
        void loadConfigurationPath(const QString& configPath);
        void refreshRecentConfigurationsMenu();
        void refreshRecentImagesMenu();
        void updateWelcome();
        void placeWelcome();
        void saveSession();
        void restoreSessionPrompt();
        void unloadConfigurationWithConfirmation();
        void setFullScreenEnabled(bool enabled);

        scopeone::core::ImageSceneModel* m_imageSceneModel{nullptr};
        PreviewWidget* m_previewWidget{nullptr};
        ConsoleWidget* m_consoleWidget{nullptr};
        scopeone::core::LocalApiServer* m_localApiServer{nullptr};

        QDockWidget* m_propertyDockWidget{nullptr};
        QDockWidget* m_configPresetDockWidget{nullptr};
        DevicePropertyWidget* m_propertyBrowser{nullptr};
        ConfigPresetWidget* m_configPresetWidget{nullptr};

        QDockWidget* m_recordingDockWidget{nullptr};
        RecordingWidget* m_recordingWidget{nullptr};
        QDockWidget* m_imageGalleryDockWidget{nullptr};
        ImageGalleryWidget* m_imageGalleryWidget{nullptr};
        ImageWorkspace* m_imageWorkspace{nullptr};

        DeviceControlWidget* m_deviceControlWidget{nullptr};

        ImageProcessingWidget* m_imageProcessingWidget{nullptr};

        QDockWidget* m_controlDockWidget{nullptr};
        QDockWidget* m_viewDockWidget{nullptr};
        QDockWidget* m_analyzeDockWidget{nullptr};
        QDockWidget* m_processDockWidget{nullptr};
        QDockWidget* m_consoleDockWidget{nullptr};
        InspectWidget* m_inspectWidget{nullptr};

        QMenu* m_recentConfigurationsMenu{nullptr};
        QMenu* m_recentImagesMenu{nullptr};
        WelcomeOverlay* m_welcome{nullptr};
        bool m_welcomeClosed{false};
        QAction* m_liveAction{nullptr};
        QAction* m_recordAction{nullptr};
        QAction* m_openImageAction{nullptr};
        QList<QAction*> m_viewExportActions;
        QMenu* m_dockWidgetsMenu{nullptr};
        QByteArray m_defaultWindowState;

        QAction* m_toggleDimensionAction{nullptr};
        QAction* m_toggle3dColorbarAction{nullptr};
        QAction* m_reset3dAction{nullptr};
        QAction* m_loadConfigurationAction{nullptr};
        QAction* m_unloadConfigurationAction{nullptr};
        QAction* m_saveImageAsAction{nullptr};

        QPointer<QProgressDialog> m_loadConfigProgress;
        QPointer<QProgressDialog> m_closeSaveProgress;
        std::unique_ptr<ToolRegistry> m_toolRegistry;
        QLabel* m_statusMessageLabel{nullptr};
        bool m_statusIsError{false};
        QLabel* m_statusUpdateLabel{nullptr};
        QProgressBar* m_updateProgress{nullptr};
        QTimer* m_updateReadyTimer{nullptr};
        UpdateStage m_updateStage{UpdateStage::None};
        QString m_updateVersion;
        QString m_updateUrl;
        QString m_installerPath;
        bool m_installOnExit{false};
        QMenu* m_workspacesMenu{nullptr};
        UpdateChecker* m_updateChecker{nullptr};
        bool m_updateCheckUserInitiated{false};
        QLabel* m_statusCursorLabel{nullptr};
        QLabel* m_statusPreviewLabel{nullptr};
        QLabel* m_statusProcessingLabel{nullptr};
        QLabel* m_statusRecordingLabel{nullptr};
        QProgressBar* m_imageOpenProgress{nullptr};
        QTimer* m_statusMessageTimer{nullptr};
        QTimer* m_cursorRefreshTimer{nullptr};
        scopeone::core::ScopeOneCore* m_scopeonecore{nullptr};
        bool m_followingRefreshRate{false};
        QMetaObject::Connection m_refreshRateConnection;
        QString m_currentControlTarget{QStringLiteral("All")};
        QPoint m_lastPreviewMousePos{-1, -1};
        QList<std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>> m_closePendingSessions;
        int m_closeSaveTotal{0};
        bool m_closeSaveInProgress{false};
        bool m_closeAfterSave{false};
        bool m_previewRunning{false};
    };
}
