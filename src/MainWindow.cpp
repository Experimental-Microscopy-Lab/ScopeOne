#include "MainWindow.h"
#include "CommandSearchBox.h"
#include "ToolIcons.h"
#include "UpdateChecker.h"
#include "WelcomeOverlay.h"
#include "HardwareConfigurationDialog.h"

#include "scopeone/ScopeOneCore.h"
#include "AboutDialog.h"
#include "Appearance.h"
#include "InspectWidget.h"
#include "ConsoleWidget.h"
#include "DeviceControlWidget.h"
#include "DevicePropertyWidget.h"
#include "ConfigPresetWidget.h"
#include "PreviewWidget.h"
#include "scopeone/ImageSceneModel.h"
#include "ImageGalleryWidget.h"
#include "ImageWorkspace.h"
#include "scopeone/ImageWorkspace.h"
#include "ImageProcessingWidget.h"
#include "RecordingWidget.h"
#include "SettingsDialog.h"
#include "DriversDialog.h"
#include "scopeone/LocalApiServer.h"

#include <QAction>
#include <QVBoxLayout>
#include <QPushButton>
#include <QHBoxLayout>
#include <QDoubleSpinBox>
#include <QCheckBox>
#include <QToolButton>
#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QGuiApplication>
#include <QToolBar>
#include <QCloseEvent>
#include <QScreen>
#include <QShowEvent>
#include <QWindow>
#include <QCoreApplication>
#include <QDebug>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QDockWidget>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QTextEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QProgressDialog>
#include <QInputDialog>
#include <QJsonObject>
#include <optional>
#include <QDateTime>
#include <QSettings>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QStyleFactory>
#include <QStyleHints>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>
#include <QUrl>
#include <QVector>
#include <cmath>
#include <functional>
#include <memory>
#include <utility>

namespace scopeone::ui
{
    using ImageSceneModel = scopeone::core::ImageSceneModel;

    namespace
    {
        constexpr qsizetype kMaxRecentConfigurations = 8;
        // Bump when dock widgets change so stale saved layouts are ignored
        constexpr int kWindowLayoutVersion = 1;

        // The paths of a recent list whose files are still there
        QStringList existingFiles(const QStringList& paths)
        {
            QStringList found;
            for (const QString& path : paths)
            {
                if (QFileInfo(path).isFile())
                {
                    found.append(path);
                }
            }
            return found;
        }

        // Build raw layer keys for all camera ids
        QStringList rawLayerKeys(const QStringList& cameraIds)
        {
            QStringList layerKeys;
            layerKeys.reserve(cameraIds.size());
            for (const QString& cameraId : cameraIds)
            {
                layerKeys.append(scopeone::core::ScopeOneCore::rawLayerKey(cameraId));
            }
            return layerKeys;
        }

        // Apply common status label presentation
        void configureStatusLabel(QLabel* label, int minWidth, int maxWidth, const QString& tooltip)
        {
            label->setTextFormat(Qt::PlainText);
            label->setMinimumWidth(minWidth);
            if (maxWidth > 0)
            {
                label->setMaximumWidth(maxWidth);
            }
            label->setToolTip(tooltip);
            label->setContentsMargins(8, 0, 8, 0);
        }

        // Update a status label without redundant repaints
        void setStatusLabelText(QLabel* label, const QString& text, const QString& tooltip)
        {
            if (label->text() != text)
            {
                label->setText(text);
            }
            if (label->toolTip() != tooltip)
            {
                label->setToolTip(tooltip);
            }
        }

        // Update a status bar indicator with a colored status dot
        void setStatusIndicator(QLabel* label, const QString& text, const QString& tooltip, const QColor& dotColor)
        {
            const QString richText = QStringLiteral("<span style='color:%1;'>&#9679;</span> %2")
                                         .arg(dotColor.name(), text.toHtmlEscaped());
            setStatusLabelText(label, richText, tooltip);
        }

        constexpr QRgb kStatusIdleColor = 0x888d94;
        constexpr QRgb kStatusLiveColor = 0x2ecc71;
        constexpr QRgb kStatusProcessingColor = 0x3b82f6;
        constexpr QRgb kStatusRecordingColor = 0xef4444;

        // Single key shortcuts stay out of the way while text is typed
        bool isTextInput(const QWidget* widget)
        {
            return qobject_cast<const QLineEdit*>(widget) || qobject_cast<const QTextEdit*>(widget)
                || qobject_cast<const QPlainTextEdit*>(widget);
        }

        void showDock(QDockWidget* dock)
        {
            dock->show();
            dock->raise();
        }
    }

    // Build the main shell around the shared core facade
    MainWindow::MainWindow(scopeone::core::ScopeOneCore* core,
                           scopeone::core::LocalApiServer* localApiServer,
                           QWidget* parent)
        : QMainWindow(parent)
          , m_imageSceneModel(core ? core->imageSceneModel() : nullptr)
          , m_localApiServer(localApiServer)
          , m_scopeonecore(core)
    {
        m_imageWorkspace = new ImageWorkspace(core, this, this);
        setupUI();
        m_imageWorkspace->setLiveViewer(m_previewWidget);
        setupSignalWiring();
        m_consoleWidget->setApiDispatcher(
            [this](const QJsonObject& request,
                   std::function<void(const QJsonObject&)> callback)
            {
                QJsonObject routedRequest = request;
                const QString type = routedRequest.value(QStringLiteral("type")).toString();
                QJsonObject response{{QStringLiteral("type"), type}, {QStringLiteral("ok"), true}};

                if (type == QStringLiteral("set_fit_to_window"))
                {
                    m_previewWidget->setFitToWindow(routedRequest.value(QStringLiteral("enabled")).toBool());
                    response.insert(QStringLiteral("enabled"), m_previewWidget->isFitToWindow());
                    callback(response);
                    return;
                }

                if (type == QStringLiteral("set_zoom"))
                {
                    m_previewWidget->setFitToWindow(false);
                    m_previewWidget->setZoomPercent(routedRequest.value(QStringLiteral("zoomPercent")).toInt());
                    response.insert(QStringLiteral("zoomPercent"), m_previewWidget->zoomPercent());
                    callback(response);
                    return;
                }

                if (type == QStringLiteral("draw_roi")
                    || type == QStringLiteral("set_half_roi")
                    || type == QStringLiteral("clear_roi"))
                {
                    QString camera = routedRequest.value(QStringLiteral("camera")).toString();
                    if (camera.isEmpty()
                        || camera.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0)
                    {
                        camera = m_currentControlTarget;
                        if (camera.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0)
                        {
                            camera = scopeone::core::ScopeOneCore::sourceIdFromLayerKey(
                                m_imageWorkspace->activeLayerKey());
                        }
                        routedRequest.insert(QStringLiteral("camera"), camera);
                    }
                }

                if (type == QStringLiteral("draw_roi"))
                {
                    m_previewWidget->startROIDrawing(routedRequest.value(QStringLiteral("camera")).toString());
                    callback(response);
                    return;
                }

                if (type == QStringLiteral("auto_layer_levels")
                    && !routedRequest.contains(QStringLiteral("layerKey")))
                {
                    routedRequest.insert(QStringLiteral("layerKey"),
                                         m_imageWorkspace->activeLayerKey());
                }

                m_localApiServer->dispatchRequest(routedRequest, std::move(callback));
            });
        logStartupSummary();

        setWindowTitle("ScopeOne");
        setMinimumSize(1366, 768);
        resize(1600, 900);
        restoreWindowLayout();
    }

    // The live view draws as often as the screen of the window shows a frame, and follows the
    // window to another screen
    void MainWindow::showEvent(QShowEvent* event)
    {
        QMainWindow::showEvent(event);
        if (m_followingRefreshRate || !windowHandle())
        {
            return;
        }
        m_followingRefreshRate = true;
        const auto follow = [this](QScreen* screen)
        {
            disconnect(m_refreshRateConnection);
            if (!screen)
            {
                return;
            }
            m_scopeonecore->setDisplayRefreshRate(screen->refreshRate());
            m_refreshRateConnection = connect(screen, &QScreen::refreshRateChanged, this,
                                              [this](qreal rate) { m_scopeonecore->setDisplayRefreshRate(rate); });
        };
        connect(windowHandle(), &QWindow::screenChanged, this, follow);
        follow(windowHandle()->screen());
    }

    // Confirm what to do with unsaved gallery sessions
    void MainWindow::closeEvent(QCloseEvent* event)
    {
        if (m_closeSaveInProgress)
        {
            event->ignore();
            return;
        }

        saveWindowLayout();
        saveSession();

        // Core shutdown stops and finalizes the recording; confirm before cutting it short
        if (m_scopeonecore->isRecording())
        {
            const QMessageBox::StandardButton recordingReply = QMessageBox::warning(
                this,
                tr("Recording in Progress"),
                tr("A recording is still running. Stop the recording and close ScopeOne?"),
                QMessageBox::Yes | QMessageBox::Cancel,
                QMessageBox::Cancel);
            if (recordingReply != QMessageBox::Yes)
            {
                event->ignore();
                return;
            }
        }

        const auto unsavedSessions = m_imageGalleryWidget->unsavedSessions();
        if (unsavedSessions.isEmpty())
        {
            QMainWindow::closeEvent(event);
            return;
        }

        const QMessageBox::StandardButton reply = QMessageBox::warning(
            this,
            tr("Unsaved Gallery Images"),
            tr("There are %1 unsaved gallery item(s). Save them before closing?")
            .arg(unsavedSessions.size()),
            QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel,
            QMessageBox::Save);

        if (reply == QMessageBox::Cancel)
        {
            event->ignore();
            return;
        }

        if (reply == QMessageBox::Save)
        {
            event->ignore();
            m_closePendingSessions = unsavedSessions;
            m_closeSaveTotal = unsavedSessions.size();
            m_closeSaveInProgress = true;
            m_closeAfterSave = true;
            m_closeSaveProgress = new QProgressDialog(
                tr("Saving gallery images..."), tr("Keep Open"), 0, m_closeSaveTotal, this);
            m_closeSaveProgress->setWindowTitle(tr("Saving"));
            m_closeSaveProgress->setWindowModality(Qt::WindowModal);
            m_closeSaveProgress->setMinimumDuration(0);
            m_closeSaveProgress->setAutoClose(false);
            m_closeSaveProgress->setValue(0);
            connect(m_closeSaveProgress, &QProgressDialog::canceled, this, [this]()
            {
                m_closeAfterSave = false;
                m_closeSaveProgress->deleteLater();
                m_closeSaveProgress = nullptr;
            });
            m_closeSaveProgress->show();
            for (const auto& session : unsavedSessions)
            {
                m_scopeonecore->saveRecordingSession(session);
            }
            return;
        }

        QMainWindow::closeEvent(event);
    }

    // Connect core events and panel actions into one UI flow
    void MainWindow::setupSignalWiring()
    {
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::hardwareConfigurationChanged,
                this, [this]()
                {
                    const bool configurationRunning =
                        m_scopeonecore->configurationOperationRunning();
                    m_loadConfigurationAction->setEnabled(!configurationRunning);
                    m_unloadConfigurationAction->setEnabled(!configurationRunning);
                    m_recentConfigurationsMenu->setEnabled(
                        !configurationRunning && !m_recentConfigurationsMenu->isEmpty());
                    m_propertyBrowser->setEnabled(!configurationRunning);
                    m_configPresetWidget->setEnabled(!configurationRunning);
                    m_deviceControlWidget->setControlsEnabled(!configurationRunning);
                    m_toolRegistry->setEnabled(!configurationRunning);

                    syncCameraState();
                    if (!configurationRunning)
                    {
                        refreshDevicePanels(false);
                        const QStringList cameraIds = m_scopeonecore->cameraIds();
                        if (m_scopeonecore->loadedConfigurationPath().isEmpty())
                        {
                            showStatusMessage(tr("Configuration unloaded"), 3000);
                        }
                        else if (cameraIds.isEmpty())
                        {
                            showStatusMessage(tr("Configuration loaded without cameras"), 5000);
                        }
                        else
                        {
                            showStatusMessage(tr("%1 camera(s) ready").arg(cameraIds.size()), 5000);
                        }
                    }
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::hardwareDevicesChanged,
                this, [this]()
                {
                    if (m_scopeonecore->configurationOperationRunning()) return;
                    syncCameraState();
                    refreshDevicePanels(false);
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::configurationLoadFinished,
                this, &MainWindow::handleConfigurationLoadFinished);
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::configurationUnloadFinished,
                this, &MainWindow::handleConfigurationUnloadFinished);
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::deviceStateChanged,
                this, [this]()
                {
                    // Every write emits this, and reading all properties from the hardware here
                    // blocked the window for each step of a slider. The cache holds the written value.
                    if (!m_scopeonecore->configurationOperationRunning())
                    {
                        refreshDevicePanels(true);
                    }
                },
                Qt::QueuedConnection);

        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::previewStateChanged,
                this, [this](bool running)
                {
                    m_previewRunning = running;
                    {
                        const QSignalBlocker blocker(m_liveAction);
                        m_liveAction->setChecked(running);
                    }
                    m_deviceControlWidget->setPreviewRunning(running);
                    m_deviceControlWidget->setControlTargetEnabled(!running);
                    setStatusIndicator(m_statusPreviewLabel,
                                       running ? tr("Preview: Live") : tr("Preview: Idle"),
                                       running ? tr("Preview is running (click to stop)")
                                               : tr("Preview is idle (click to start)"),
                                       QColor::fromRgb(running ? kStatusLiveColor : kStatusIdleColor));
                    showStatusMessage(running ? tr("Live preview started") : tr("Live preview stopped"), 3000);
                });
        connect(m_scopeonecore,
                &scopeone::core::ScopeOneCore::imageOpenProgress,
                this,
                [this](const QString&, int percent, const QString& statusText)
                {
                    if (percent == 0)
                    {
                        m_imageOpenProgress->setRange(0, 0);
                    }
                    else
                    {
                        m_imageOpenProgress->setRange(0, 100);
                        m_imageOpenProgress->setValue(percent);
                    }
                    m_imageOpenProgress->show();
                    showStatusMessage(statusText);
                });
        connect(m_scopeonecore,
                &scopeone::core::ScopeOneCore::imageOpenFinished,
                this,
                [this](const QString& filePath,
                       const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session,
                       const QString& errorMessage)
                {
                    m_imageOpenProgress->hide();
                    if (!session)
                    {
                        showStatusMessage(errorMessage, 5000);
                        return;
                    }

                    m_scopeonecore->imageWorkspace()->openSession(session, QFileInfo(filePath).fileName());
                    // The layers of the opened image are what comes next, so the View tab comes forward
                    showDock(m_viewDockWidget);
                    m_saveImageAsAction->setEnabled(true);
                    showStatusMessage(
                        tr("Opened %1").arg(QFileInfo(filePath).fileName()),
                        5000);
                });

        connect(m_imageWorkspace, &ImageWorkspace::mousePositionChanged,
                this, &MainWindow::handlePreviewMousePosition);
        connect(m_previewWidget, &PreviewWidget::roiDrawn,
                this, &MainWindow::handleRoiDrawn);
        connect(m_previewWidget, &PreviewWidget::imageFilesDropped,
                this, &MainWindow::openImages);
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::previewRawFrameReady,
                this, [this](const scopeone::core::ImageFrame& frame)
                {
                    if (!frame.isValid())
                    {
                        return;
                    }
                    m_previewWidget->setGraphRawFrame(frame);
                    schedulePreviewCursorStatusRefresh();
                });

        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::previewProcessedFrameReady,
                this, [this](const scopeone::core::ImageFrame& frame)
                {
                    m_previewWidget->setGraphProcessedFrame(frame);
                    schedulePreviewCursorStatusRefresh();
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::staticFramePublished,
                this, [this](const QString& sourceId,
                             const QString&,
                             const scopeone::core::ImageFrame& frame)
                {
                    const QString layerKey = m_previewWidget->setGraphStaticLayerFrame(sourceId, frame);
                    m_previewWidget->setLayerSliceCount(
                        layerKey,
                        m_scopeonecore->imageWorkspace()->layerSliceCount(layerKey));
                    m_previewWidget->setLayerStackShape(layerKey, m_scopeonecore->imageWorkspace()->layerStackShape(layerKey));
                    m_previewWidget->setLayerComposite(layerKey, m_scopeonecore->imageWorkspace()->isComposite(layerKey));
                    schedulePreviewCursorStatusRefresh();
                });
        connect(m_scopeonecore->imageWorkspace(), &scopeone::core::ImageWorkspace::stackShapeChanged, this, [this](const QString& layerKey)
        {
            m_previewWidget->setLayerStackShape(layerKey, m_scopeonecore->imageWorkspace()->layerStackShape(layerKey));
            m_previewWidget->setLayerComposite(layerKey, m_scopeonecore->imageWorkspace()->isComposite(layerKey));
        });
        connect(m_previewWidget, &PreviewWidget::layerCompositeRequested, this,
                [this](const QString& layerKey, bool enabled) { m_scopeonecore->imageWorkspace()->setComposite(layerKey, enabled); });
        connect(m_previewWidget, &PreviewWidget::layerSliceIndexRequested,
                this, [this](const QString& layerKey, int sliceIndex)
                {
                    m_scopeonecore->imageWorkspace()->setLayerSliceIndex(layerKey, sliceIndex);
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::staticFrameRemoved,
                this, [this](const QString& sourceId)
                {
                    const QString layerKey = scopeone::core::ScopeOneCore::staticLayerKey(sourceId);
                    m_previewWidget->removeStaticLayer(layerKey);
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::previewToolFrameReady,
                this, [this](const scopeone::core::ImageFrame& frame)
                {
                    m_previewWidget->setGraphToolLayerFrame(frame.cameraId, frame);
                    schedulePreviewCursorStatusRefresh();
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::staticFramesCleared,
                this, [this]()
                {
                    m_previewWidget->clearStaticLayers();
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::liveFramesCleared,
                this, [this](const QString& sourceId)
                {
                    m_previewWidget->clearSourceFrames(sourceId);
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::processedFramesCleared,
                this, [this]()
                {
                    m_previewWidget->clearProcessedFrames();
                });

        connect(m_deviceControlWidget, &DeviceControlWidget::startPreviewRequested,
                this, [this]()
                {
                    if (!m_scopeonecore->startPreview(m_currentControlTarget))
                    {
                        showStatusMessage(tr("Failed to start preview"), 5000);
                        qWarning().noquote() << QStringLiteral("Failed to start preview for %1")
                                                  .arg(m_currentControlTarget);
                    }
                });

        connect(m_deviceControlWidget, &DeviceControlWidget::stopPreviewRequested,
                this, [this]()
                {
                    QString error;
                    if (!m_scopeonecore->stopPreview(m_currentControlTarget, &error))
                    {
                        const QString message = error.isEmpty() ? tr("Failed to stop preview") : error;
                        showStatusMessage(message, 5000);
                        qWarning().noquote() << QStringLiteral("Failed to stop preview for %1: %2")
                                                  .arg(m_currentControlTarget, message);
                    }
                });

        connect(m_deviceControlWidget, &DeviceControlWidget::requestDrawROI,
                this, [this](const QString& cameraId)
                {
                    m_previewWidget->startROIDrawing(cameraId);
                });

        connect(m_deviceControlWidget, &DeviceControlWidget::requestHalfROI,
                this, [this](const QString& cameraId)
                {
                    if (m_scopeonecore->setHalfROI(cameraId))
                    {
                        int x = 0;
                        int y = 0;
                        int width = 0;
                        int height = 0;
                        m_scopeonecore->getROI(cameraId, x, y, width, height);
                        qInfo().noquote() << QString("Half ROI set for %1: %2x%3 at (%4,%5)")
                                             .arg(cameraId).arg(width).arg(height).arg(x).arg(y);
                    }
                    else
                    {
                        showStatusMessage(tr("Failed to set Half ROI"), 5000);
                        qWarning().noquote() << QString("Failed to set half ROI for %1").arg(cameraId);
                    }
                });

        connect(m_deviceControlWidget, &DeviceControlWidget::requestClearROI,
                this, [this](const QString& cameraId)
                {
                    if (m_scopeonecore->clearROI(cameraId))
                    {
                        qInfo().noquote() << QString("ROI restored for %1").arg(cameraId);
                    }
                    else
                    {
                        showStatusMessage(tr("Failed to restore ROI"), 5000);
                        qWarning().noquote() << QString("Failed to restore ROI for %1").arg(cameraId);
                    }
                });

        connect(m_previewWidget, &PreviewWidget::stageStepRequested,
                m_deviceControlWidget, &DeviceControlWidget::moveXYStep);
        connect(m_previewWidget, &PreviewWidget::stageZStepRequested,
                m_deviceControlWidget, &DeviceControlWidget::moveZStep);

        connect(m_deviceControlWidget, &DeviceControlWidget::controlTargetChanged,
                this, &MainWindow::updateControlTarget);
        connect(m_deviceControlWidget, &DeviceControlWidget::exposureValueChanged,
                this, [this](double ms)
                {
                    QString error;
                    if (!m_scopeonecore->setExposure(m_currentControlTarget, ms, &error))
                    {
                        showStatusMessage(error.isEmpty() ? tr("Failed to set exposure") : error, 5000);
                        qWarning().noquote() << QString("Failed to set exposure: %1 ms").arg(ms);
                        m_deviceControlWidget->refreshCameraParameters();
                    }
                });

        connect(m_imageProcessingWidget, &ImageProcessingWidget::processingStarted,
                this, [this]()
                {
                    m_scopeonecore->imageWorkspace()->setActiveDocument({});
                    setStatusIndicator(m_statusProcessingLabel,
                                       tr("Processing: Live"),
                                       tr("Processing is running (click to open Process panel)"),
                                       QColor::fromRgb(kStatusProcessingColor));
                    showStatusMessage(tr("Image processing started"), 3000);
                    const QStringList availableCameraIds = m_previewWidget->availableCameraIds();
                    QStringList visibleLayerKeys;
                    for (const QString& cameraId : availableCameraIds)
                    {
                        visibleLayerKeys.append(scopeone::core::ScopeOneCore::rawLayerKey(cameraId));
                        visibleLayerKeys.append(scopeone::core::ScopeOneCore::processedLayerKey(cameraId));
                    }

                    m_imageWorkspace->setVisibleLayers(visibleLayerKeys, true);
                });
        connect(m_imageProcessingWidget, &ImageProcessingWidget::processingStopped,
                this, [this]()
                {
                    setStatusIndicator(m_statusProcessingLabel,
                                       tr("Processing: Off"),
                                       tr("Processing is off (click to open Process panel)"),
                                       QColor::fromRgb(kStatusIdleColor));
                    showStatusMessage(tr("Image processing stopped"), 3000);
                    const QStringList visibleLayerKeys =
                        rawLayerKeys(m_previewWidget->availableCameraIds());
                    m_imageWorkspace->setVisibleLayers(visibleLayerKeys);
                });
        connect(m_imageProcessingWidget, &ImageProcessingWidget::processedLayerReady,
                this, [this](const QString& layerKey)
                {
                    m_imageWorkspace->setActiveLayerKey(layerKey);
                    showLayers({layerKey});
                    showStatusMessage(tr("Processed image added to preview"), 5000);
                });
        connect(m_imageProcessingWidget, &ImageProcessingWidget::processedStackReady,
                this, [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                {
                    m_imageGalleryWidget->addSession(session, tr("Processed Stack"));
                    m_scopeonecore->imageWorkspace()->openSession(session, tr("Processed Stack"));
                });

        connect(m_scopeonecore->imageWorkspace(), &scopeone::core::ImageWorkspace::sessionAvailable,
                m_imageGalleryWidget, &ImageGalleryWidget::addSession);
        connect(m_imageWorkspace, &ImageWorkspace::activeViewerChanged,
                this, [this]()
                {
                    m_deviceControlWidget->setViewerContext(m_scopeonecore->imageWorkspace()->activeDocumentId().isEmpty());
                    updateDimensionViewActions();
                });
        connect(m_imageWorkspace, &ImageWorkspace::viewDimensionModeChanged,
                this, &MainWindow::updateDimensionViewActions);
        connect(m_scopeonecore->imageWorkspace(), &scopeone::core::ImageWorkspace::activeDocumentChanged,
                this, [this](const QString& documentId)
                {
                    m_saveImageAsAction->setEnabled(!documentId.isEmpty());
                });
        connect(m_scopeonecore->imageWorkspace(), &scopeone::core::ImageWorkspace::documentSaveFinished,
                this, [this](const QString&, bool success, const QString& message)
                {
                    showStatusMessage(message, success ? 5000 : 8000);
                });

        connect(m_recordingWidget, &RecordingWidget::storageWarning, this,
                [this](const QString& title, const QString& message)
                {
                    notifyError(title, message);
                });
        connect(m_deviceControlWidget, &DeviceControlWidget::snapRequested, this, &MainWindow::snap);
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::snapFinished,
                this,
                [this](const QString&,
                       const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session,
                       const QString& error)
                {
                    if (!session)
                    {
                        showStatusMessage(tr("Snap failed: %1").arg(error), 5000);
                        return;
                    }
                    m_imageGalleryWidget->addSession(session);
                    showDock(m_imageGalleryDockWidget);
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::recordingStopped,
                this,
                [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                {
                    m_imageGalleryWidget->addSession(session);
                    showDock(m_imageGalleryDockWidget);
                    QTimer::singleShot(0, m_deviceControlWidget, &DeviceControlWidget::refreshCameraParameters);
                    showSaveResult(*session);
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::recordingStateChanged,
                this, [this](bool recording)
                {
                    setStatusIndicator(m_statusRecordingLabel,
                                       recording ? tr("Recording: Active") : tr("Recording: Idle"),
                                       recording ? tr("Recording is active (click to open Recording panel)")
                                                 : tr("Recording is idle (click to open Recording panel)"),
                                       QColor::fromRgb(recording ? kStatusRecordingColor : kStatusIdleColor));
                    {
                        const QSignalBlocker blocker(m_recordAction);
                        m_recordAction->setChecked(recording);
                    }
                    showStatusMessage(recording ? tr("Recording started") : tr("Recording stopped"), 3000);
                });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::recordingSessionSaveFinished,
                this,
                [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                {
                    handleCloseSaveFinished(session);
                    if (session->isSaved())
                    {
                        m_imageGalleryWidget->markSessionSaved(session);
                    }
                    showSaveResult(*session);
                });
        connect(m_imageGalleryWidget, &ImageGalleryWidget::sessionOpenRequested,
                this,
                [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                {
                    if (!session || !session->hasRecordedOutput())
                    {
                        showStatusMessage(tr("No gallery image available for preview"), 5000);
                        return;
                    }
                    m_scopeonecore->imageWorkspace()->openSession(session);
                    // The layers of the opened image are what comes next, so the View tab comes forward
                    showDock(m_viewDockWidget);
                });
        connect(m_imageGalleryWidget, &ImageGalleryWidget::sessionRemoved,
                this,
                [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                {
                    m_scopeonecore->closeRecordingSession(
                        session->capturePlan().experimentId);
                });
        connect(m_imageGalleryWidget, &ImageGalleryWidget::saveSessionsRequested,
                this,
                [this](const QList<std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>>& sessions)
                {
                    for (const auto& session : sessions)
                    {
                        m_scopeonecore->saveRecordingSession(session);
                    }
                });
        connect(m_imageGalleryWidget, &ImageGalleryWidget::saveSessionAsRequested,
                this,
                [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                {
                    scopeone::core::ScopeOneCore::RecordingSaveOptions options;
                    if (!askSaveOptions(this, session->capturePlan().baseName, options))
                    {
                        return;
                    }
                    if (!m_scopeonecore->saveRecordingSession(session, options))
                    {
                        showStatusMessage(tr("Could not start saving the selected session"), 5000);
                    }
                });

        connectPropertyPanels();
    }

    // Connect property and preset panels to logging and refresh actions
    void MainWindow::connectPropertyPanels()
    {
        connect(m_propertyBrowser, &DevicePropertyWidget::propertyChanged,
                this, [this](const QString& device, const QString& property, const QString& value)
                {
                    const QString message = QStringLiteral("Property changed: %1.%2 = %3")
                                            .arg(device, property, value);
                    // The action log records the change; written here too, the log held some operations and
                    // not others, which read as if the others had not been recorded
                    showStatusMessage(message, 3000);
                });
        connect(m_propertyBrowser, &DevicePropertyWidget::errorOccurred,
                this, [this](const QString& message)
                {
                    showStatusMessage(message, 5000);
                    qCritical().noquote() << message;
                });
        connect(m_configPresetWidget, &ConfigPresetWidget::configChanged,
                this, [](const QString& group, const QString& preset)
                {
                    qInfo().noquote() << QString("Config changed: %1 = %2").arg(group, preset);
                });
        connect(m_configPresetWidget, &ConfigPresetWidget::errorOccurred,
                this, [this](const QString& message)
                {
                    showStatusMessage(message, 5000);
                    qCritical().noquote() << message;
                });
    }

    // Create the preview area and all docked tool panels
    void MainWindow::setupUI()
    {
        m_previewWidget = new PreviewWidget(m_imageSceneModel, this);
        m_previewWidget->setPixelSizeCallback([this](const QString& layerKey)
        {
            return m_imageWorkspace->pixelSizeUm(layerKey);
        });
        // Remember the scale bar choice across launches
        {
            QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
            m_previewWidget->setScaleBarVisible(
                settings.value(QStringLiteral("View/scaleBarVisible"), true).toBool());
        }
        connect(m_previewWidget, &PreviewWidget::scaleBarVisibilityChanged, this, [](bool visible)
        {
            QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
            settings.setValue(QStringLiteral("View/scaleBarVisible"), visible);
        });
        setCentralWidget(m_imageWorkspace->viewerHost());
        m_welcome = new WelcomeOverlay(this);
        {
            QDir dir(QCoreApplication::applicationDirPath());
            for (int depth = 0; depth < 4; ++depth)
            {
                const QString candidate = dir.filePath(QStringLiteral("config/MMConfig_demo.cfg"));
                if (QFileInfo::exists(candidate))
                {
                    m_welcome->setDemoConfiguration(QFileInfo(candidate).absoluteFilePath());
                    break;
                }
                if (!dir.cdUp())
                {
                    break;
                }
            }
        }
        installEventFilter(this);
        m_imageWorkspace->viewerHost()->installEventFilter(this);
        connect(m_welcome, &WelcomeOverlay::openImageRequested, this, &MainWindow::openImageDialog);
        connect(m_welcome, &WelcomeOverlay::loadConfigurationRequested, this, &MainWindow::loadConfigurationFromDialog);
        connect(m_welcome, &WelcomeOverlay::newConfigurationRequested, this, [this]() { openHardwareConfiguration(); });
        connect(m_welcome, &WelcomeOverlay::imageChosen, this, [this](const QString& path) { openImages({path}); });
        connect(m_welcome, &WelcomeOverlay::configurationChosen, this, &MainWindow::loadConfigurationPath);
        connect(m_welcome, &WelcomeOverlay::closeRequested, this, [this]()
        {
            m_welcomeClosed = true;
            m_welcome->hide();
        });
        connect(m_previewWidget, &PreviewWidget::availableLayerKeysChanged, this, [this]() { updateWelcome(); });
        connect(m_scopeonecore->imageWorkspace(), &scopeone::core::ImageWorkspace::documentsChanged, this, [this]() { updateWelcome(); });
        QTimer::singleShot(0, this, [this]() { updateWelcome(); });
        QTimer::singleShot(400, this, &MainWindow::restoreSessionPrompt);
        setupTools();

        setupStatusBar();
        setupDeviceControl();
        setupInspect();
        setupImageProcessing();
        setupMenuBar();
        setupPropertyBrowser();
        setupRecording();
        setupImageGallery();
        setTabPosition(Qt::LeftDockWidgetArea, QTabWidget::North);
        updateDockWidgetMenu();

        // A newer release that an earlier check found stays visible until the application is updated
        {
            QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
            const QString version = settings.value(QStringLiteral("Updates/availableVersion")).toString();
            if (!version.isEmpty() && UpdateChecker::isNewer(version, QCoreApplication::applicationVersion()))
            {
                showUpdateAvailable(version, QUrl(settings.value(QStringLiteral("Updates/availableUrl")).toString()));
            }
        }

        // Look for a newer release a few seconds after the start, at most once a day
        QTimer::singleShot(8000, this, [this]()
        {
            QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
            if (!settings.value(QStringLiteral("Updates/checkAtStartup"), true).toBool())
            {
                return;
            }
            const qint64 now = QDateTime::currentSecsSinceEpoch();
            if (now - settings.value(QStringLiteral("Updates/lastCheck"), 0).toLongLong() < 24 * 3600)
            {
                return;
            }
            settings.setValue(QStringLiteral("Updates/lastCheck"), now);
            checkForUpdates(false);
        });
    }

    // Lists the built-in and the saved arrangements of the panels
    void MainWindow::rebuildWorkspacesMenu()
    {
        m_workspacesMenu->clear();

        // The built-in arrangements start from the default layout, so they do not depend on where
        // the panels were moved to
        const auto fromDefaultLayout = [this]()
        {
            if (!m_defaultWindowState.isEmpty())
            {
                restoreState(m_defaultWindowState, kWindowLayoutVersion);
            }
        };
        // Acquire: the controls and the recording panel in front
        connect(m_workspacesMenu->addAction(tr("Acquire (controls and recording)")), &QAction::triggered,
                this, [this, fromDefaultLayout]()
                {
                    fromDefaultLayout();
                    for (QDockWidget* dock : {m_controlDockWidget, m_recordingDockWidget})
                    {
                        dock->show();
                    }
                    m_controlDockWidget->raise();
                    m_recordingDockWidget->raise();
                });
        // Analyze: the histogram and layers (View) under the selection and profile (Analyze), so
        // both can be read together. The gallery comes forward and the acquisition panels go.
        connect(m_workspacesMenu->addAction(tr("Analyze (view, inspect and gallery)")), &QAction::triggered,
                this, [this, fromDefaultLayout]()
                {
                    fromDefaultLayout();
                    m_controlDockWidget->hide();
                    m_recordingDockWidget->hide();
                    // View leaves the tabs and is put below Analyze
                    removeDockWidget(m_viewDockWidget);
                    addDockWidget(Qt::RightDockWidgetArea, m_viewDockWidget, Qt::Vertical);
                    m_analyzeDockWidget->show();
                    m_viewDockWidget->show();
                    m_analyzeDockWidget->raise();
                    resizeDocks({m_analyzeDockWidget, m_viewDockWidget}, {1, 1}, Qt::Vertical);
                    showDock(m_imageGalleryDockWidget);
                });
        m_workspacesMenu->addSeparator();

        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        settings.beginGroup(QStringLiteral("Workspaces"));
        const QStringList names = settings.childKeys();
        for (const QString& name : names)
        {
            const QByteArray state = settings.value(name).toByteArray();
            connect(m_workspacesMenu->addAction(name), &QAction::triggered, this, [this, state, name]()
            {
                if (!restoreState(state, kWindowLayoutVersion))
                {
                    notifyError(tr("Workspace"), tr("The workspace '%1' could not be restored.").arg(name));
                }
            });
        }
        settings.endGroup();
        m_workspacesMenu->addSeparator();
        connect(m_workspacesMenu->addAction(tr("Save Current Layout...")), &QAction::triggered,
                this, [this]() { saveWorkspace(); });
        if (!names.isEmpty())
        {
            QMenu* removeMenu = m_workspacesMenu->addMenu(tr("Delete"));
            for (const QString& name : names)
            {
                connect(removeMenu->addAction(name), &QAction::triggered, this, [this, name]()
                {
                    QSettings stored(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
                    stored.remove(QStringLiteral("Workspaces/") + name);
                    rebuildWorkspacesMenu();
                });
            }
        }
    }

    // Stores the arrangement of the panels under a name chosen by the user
    void MainWindow::saveWorkspace()
    {
        bool accepted = false;
        const QString name = QInputDialog::getText(this,
                                                   tr("Save Layout"),
                                                   tr("Name of the workspace:"),
                                                   QLineEdit::Normal,
                                                   QString(),
                                                   &accepted).trimmed();
        if (!accepted || name.isEmpty())
        {
            return;
        }
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        settings.setValue(QStringLiteral("Workspaces/") + name, saveState(kWindowLayoutVersion));
        rebuildWorkspacesMenu();
    }

    // The tools in src/tools register themselves, so the menu lists whatever was built in
    void MainWindow::setupTools()
    {
        m_toolRegistry = std::make_unique<ToolRegistry>(*this);
    }

    scopeone::core::ScopeOneCore& MainWindow::core() const
    {
        return *m_scopeonecore;
    }

    QString MainWindow::currentLayerKey() const
    {
        return m_imageWorkspace->activeLayerKey();
    }

    void MainWindow::showLayers(const QStringList& layerKeys, bool sideBySide)
    {
        m_imageWorkspace->setVisibleLayers(layerKeys, sideBySide);
    }

    void MainWindow::showToolStatus(const QString& message, int timeoutMs)
    {
        showStatusMessage(message, timeoutMs);
    }

    void MainWindow::presentSession(
        const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session,
        const QString& title)
    {
        if (!session)
        {
            return;
        }
        m_imageGalleryWidget->addSession(session, title);
        m_scopeonecore->imageWorkspace()->openSession(session, title);
        showStatusMessage(tr("Images added to Gallery"), 5000);
    }

    // An error of ScopeOne's own work: shown and logged. An error that Core reports has been
    // logged by Core already and is only shown, with showError.
    void MainWindow::notifyError(const QString& title, const QString& message)
    {
        qWarning().noquote() << QStringLiteral("%1: %2").arg(title, message);
        showError(title, message);
    }

    void MainWindow::showError(const QString& title, const QString& message)
    {
        // One line in the status bar. The tooltip has everything, and so does the console.
        const QString firstLine = message.section(QLatin1Char('\n'), 0, 0).trimmed();
        m_statusIsError = true;
        m_statusMessageTimer->stop();
        setStatusLabelText(m_statusMessageLabel,
                           QStringLiteral("%1: %2").arg(title, firstLine),
                           QStringLiteral("%1\n\n%2\n\n%3")
                               .arg(title, message, tr("Click to open the Console.")));
        // The color and weight are set on the label itself and not by a style sheet, so that the label keeps
        // following the palette of the theme
        QPalette errorPalette = m_statusMessageLabel->palette();
        errorPalette.setColor(QPalette::WindowText, QColor(0xc0, 0x39, 0x2b));
        m_statusMessageLabel->setPalette(errorPalette);
        QFont errorFont = m_statusMessageLabel->font();
        errorFont.setBold(true);
        m_statusMessageLabel->setFont(errorFont);
        m_statusMessageLabel->setCursor(Qt::PointingHandCursor);
    }

    // Shows the link to a newer release at the right of the status bar
    void MainWindow::showUpdateAvailable(const QString& version, const QUrl& url)
    {
        m_statusUpdateLabel->setText(QStringLiteral("<a href=\"%1\">%2</a>")
                                         .arg(url.toString().toHtmlEscaped(),
                                              tr("Update available: %1").arg(version.toHtmlEscaped())));
        m_statusUpdateLabel->setToolTip(tr("ScopeOne %1 is out. You are using %2. Click to open the release page.")
                                            .arg(version, QCoreApplication::applicationVersion()));
        m_statusUpdateLabel->show();
    }

    bool MainWindow::eventFilter(QObject* watched, QEvent* event)
    {
        if (watched == m_statusMessageLabel && m_statusIsError
            && event->type() == QEvent::MouseButtonRelease)
        {
            // The full text of the error is in the console
            showDock(m_consoleDockWidget);
            showStatusMessage(QString(), 0);
            return true;
        }
        // The welcome card follows the window and the viewer
        if (m_welcome->isVisible()
            && ((watched == m_imageWorkspace->viewerHost() && event->type() == QEvent::Resize)
                || (watched == this && (event->type() == QEvent::Move || event->type() == QEvent::Resize))))
        {
            placeWelcome();
        }
        else if (watched == m_statusCursorLabel && event->type() == QEvent::MouseButtonPress)
        {
            QGuiApplication::clipboard()->setText(m_statusCursorLabel->text());
            showStatusMessage(tr("Copied the pixel readout"), 2500);
        }
        else if (watched == m_statusPreviewLabel && event->type() == QEvent::MouseButtonRelease)
        {
            if (m_liveAction && m_liveAction->isEnabled())
            {
                m_liveAction->trigger();
            }
            return true;
        }
        else if (watched == m_statusProcessingLabel && event->type() == QEvent::MouseButtonRelease)
        {
            showDock(m_processDockWidget);
            return true;
        }
        else if (watched == m_statusRecordingLabel && event->type() == QEvent::MouseButtonRelease)
        {
            showDock(m_recordingDockWidget);
            return true;
        }
        else if (watched == m_statusHaltLabel && event->type() == QEvent::MouseButtonRelease)
        {
            m_scopeonecore->resetHalt();
            return true;
        }
        return QMainWindow::eventFilter(watched, event);
    }

    void MainWindow::checkForUpdates(bool userInitiated)
    {
        if (!m_updateChecker)
        {
            m_updateChecker = new UpdateChecker(this);
            connect(m_updateChecker, &UpdateChecker::updateAvailable, this,
                    [this](const QString& version, const QUrl& url)
                    {
                        // Remembered, so that the link is there at the next start without asking again
                        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
                        settings.setValue(QStringLiteral("Updates/availableVersion"), version);
                        settings.setValue(QStringLiteral("Updates/availableUrl"), url.toString());
                        showUpdateAvailable(version, url);
                        if (m_updateCheckUserInitiated)
                        {
                            showStatusMessage(tr("ScopeOne %1 is available").arg(version), 10000);
                        }
                    });
            connect(m_updateChecker, &UpdateChecker::upToDate, this, [this](const QString& version)
            {
                QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
                settings.remove(QStringLiteral("Updates/availableVersion"));
                settings.remove(QStringLiteral("Updates/availableUrl"));
                m_statusUpdateLabel->hide();
                if (m_updateCheckUserInitiated)
                {
                    showStatusMessage(tr("ScopeOne is up to date (%1)").arg(version), 8000);
                }
            });
            connect(m_updateChecker, &UpdateChecker::failed, this, [this](const QString& message)
            {
                // A check at startup that cannot reach GitHub is not worth a message
                if (m_updateCheckUserInitiated)
                {
                    notifyError(tr("Could not check for updates"), message);
                }
                else
                {
                    qInfo().noquote() << QStringLiteral("Check for updates failed: %1").arg(message);
                }
            });
        }
        if (m_updateChecker->isChecking())
        {
            return;
        }
        m_updateCheckUserInitiated = userInitiated;
        m_updateChecker->check();
    }

    // Create the shared status strip for transient and persistent state
    void MainWindow::setupStatusBar()
    {
        auto* bar = statusBar();
        bar->setSizeGripEnabled(false);

        m_statusMessageLabel = new QLabel(tr("Ready"), this);
        configureStatusLabel(m_statusMessageLabel, 260, 0, tr("Latest operation message"));

        m_statusCursorLabel = new QLabel(tr("X: -  Y: - | -"), this);
        m_statusCursorLabel->installEventFilter(this);
        configureStatusLabel(m_statusCursorLabel, 260, 480, tr("Pixel readout"));

        m_statusPreviewLabel = new QLabel(this);
        configureStatusLabel(m_statusPreviewLabel, 110, 145, tr("Preview state (click to toggle)"));
        m_statusPreviewLabel->setTextFormat(Qt::RichText);
        m_statusPreviewLabel->setCursor(Qt::PointingHandCursor);
        m_statusPreviewLabel->installEventFilter(this);
        setStatusIndicator(m_statusPreviewLabel, tr("Preview: Idle"),
                           tr("Preview is idle (click to start)"), QColor::fromRgb(kStatusIdleColor));

        m_statusProcessingLabel = new QLabel(this);
        configureStatusLabel(m_statusProcessingLabel, 130, 165, tr("Processing state (click to open Process panel)"));
        m_statusProcessingLabel->setTextFormat(Qt::RichText);
        m_statusProcessingLabel->setCursor(Qt::PointingHandCursor);
        m_statusProcessingLabel->installEventFilter(this);
        setStatusIndicator(m_statusProcessingLabel, tr("Processing: Off"),
                           tr("Processing is off (click to open Process panel)"), QColor::fromRgb(kStatusIdleColor));

        m_statusRecordingLabel = new QLabel(this);
        configureStatusLabel(m_statusRecordingLabel, 130, 165, tr("Recording state (click to open Recording panel)"));
        m_statusRecordingLabel->setTextFormat(Qt::RichText);
        m_statusRecordingLabel->setCursor(Qt::PointingHandCursor);
        m_statusRecordingLabel->installEventFilter(this);
        setStatusIndicator(m_statusRecordingLabel, tr("Recording: Idle"),
                           tr("Recording is idle (click to open Recording panel)"), QColor::fromRgb(kStatusIdleColor));

        // Shown while ScopeOne is halted, and clicked by the operator to reset the halt
        m_statusHaltLabel = new QLabel(this);
        configureStatusLabel(m_statusHaltLabel, 110, 200, QString());
        m_statusHaltLabel->setTextFormat(Qt::RichText);
        m_statusHaltLabel->setCursor(Qt::PointingHandCursor);
        m_statusHaltLabel->installEventFilter(this);
        m_statusHaltLabel->hide();
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::halted, this, [this](const QString& reason)
        {
            setStatusIndicator(m_statusHaltLabel, tr("Halted"),
                               tr("%1\nClick to reset the halt; nothing starts again").arg(reason),
                               QColor::fromRgb(kStatusRecordingColor));
            m_statusHaltLabel->show();
        });
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::haltReset, m_statusHaltLabel, &QLabel::hide);

        m_imageOpenProgress = new QProgressBar(this);
        m_imageOpenProgress->setRange(0, 100);
        m_imageOpenProgress->setValue(0);
        m_imageOpenProgress->setTextVisible(false);
        m_imageOpenProgress->setFixedSize(120, 14);
        m_imageOpenProgress->setToolTip(tr("Image loading progress"));
        m_imageOpenProgress->hide();

        m_statusUpdateLabel = new QLabel(this);
        m_statusUpdateLabel->setTextFormat(Qt::RichText);
        m_statusUpdateLabel->setOpenExternalLinks(true);
        m_statusUpdateLabel->setContentsMargins(8, 0, 8, 0);
        m_statusUpdateLabel->hide();
        m_statusMessageLabel->installEventFilter(this);

        bar->addWidget(m_statusMessageLabel, 1);
        bar->addPermanentWidget(m_statusUpdateLabel);
        bar->addPermanentWidget(m_imageOpenProgress);
        bar->addPermanentWidget(m_statusCursorLabel);
        bar->addPermanentWidget(m_statusPreviewLabel);
        bar->addPermanentWidget(m_statusProcessingLabel);
        bar->addPermanentWidget(m_statusRecordingLabel);
        bar->addPermanentWidget(m_statusHaltLabel);

        m_statusMessageTimer = new QTimer(this);
        m_statusMessageTimer->setSingleShot(true);
        connect(m_statusMessageTimer, &QTimer::timeout, this, [this]()
        {
            setStatusLabelText(m_statusMessageLabel, tr("Ready"), tr("Latest operation message"));
        });

        m_cursorRefreshTimer = new QTimer(this);
        m_cursorRefreshTimer->setInterval(50);
        m_cursorRefreshTimer->setSingleShot(true);
        connect(m_cursorRefreshTimer, &QTimer::timeout,
                this, &MainWindow::refreshPreviewCursorStatus);
    }

    // Create application menus and persistent actions
    void MainWindow::setupMenuBar()
    {
        auto* fileMenu = menuBar()->addMenu(tr("&File"));
        m_loadConfigurationAction = fileMenu->addAction(tr("&Load Configuration..."));
        connect(m_loadConfigurationAction, &QAction::triggered,
                this, &MainWindow::loadConfigurationFromDialog);
        m_recentConfigurationsMenu = fileMenu->addMenu(tr("&Recent Configurations"));
        connect(m_recentConfigurationsMenu, &QMenu::aboutToShow,
                this, &MainWindow::refreshRecentConfigurationsMenu);
        refreshRecentConfigurationsMenu();
        m_unloadConfigurationAction = fileMenu->addAction(tr("&Unload Configuration"));
        connect(m_unloadConfigurationAction, &QAction::triggered,
                this, &MainWindow::unloadConfigurationWithConfirmation);
        fileMenu->addSeparator();
        auto* openImageAction = fileMenu->addAction(tr("&Open Image..."));
        m_openImageAction = openImageAction;
        openImageAction->setShortcut(QKeySequence::Open);
        connect(openImageAction, &QAction::triggered, this, &MainWindow::openImageDialog);
        m_recentImagesMenu = fileMenu->addMenu(tr("Recent &Images"));
        connect(m_recentImagesMenu, &QMenu::aboutToShow, this, &MainWindow::refreshRecentImagesMenu);
        refreshRecentImagesMenu();
        m_saveImageAsAction = fileMenu->addAction(tr("Save Image &As..."));
        m_saveImageAsAction->setShortcut(QKeySequence::Save);
        m_saveImageAsAction->setEnabled(false);
        connect(m_saveImageAsAction, &QAction::triggered,
                m_imageWorkspace, [this]() { m_imageWorkspace->saveDocumentAs(); });
        fileMenu->addSeparator();
        auto* exitAction = fileMenu->addAction(tr("E&xit"));
        exitAction->setShortcut(QKeySequence::Quit);
        connect(exitAction, &QAction::triggered, this, &QWidget::close);

        auto* viewMenu = menuBar()->addMenu(tr("&View"));
        auto* fullScreenAction = viewMenu->addAction(tr("&Full Screen"));
        fullScreenAction->setCheckable(true);
        fullScreenAction->setShortcut(QKeySequence::FullScreen);
        connect(fullScreenAction, &QAction::toggled,
                this, &MainWindow::setFullScreenEnabled);

        auto* fitToWindowAction = viewMenu->addAction(tr("Fit to &Window"));
        fitToWindowAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+0")));
        connect(fitToWindowAction, &QAction::triggered, this, [this]()
        {
            m_previewWidget->setFitToWindow(true);
        });

        auto* actualSizeAction = viewMenu->addAction(tr("&Actual Size (100%)"));
        actualSizeAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+1")));
        const auto zoomTo = [this](int percent)
        {
            m_previewWidget->setFitToWindow(false);
            m_previewWidget->setZoomPercent(percent);
        };
        connect(actualSizeAction, &QAction::triggered, this, [zoomTo]() { zoomTo(100); });

        auto* zoomInAction = viewMenu->addAction(tr("Zoom &In"));
        zoomInAction->setShortcuts({QKeySequence::ZoomIn, QKeySequence(QStringLiteral("Ctrl+=")), QKeySequence(QStringLiteral("Ctrl++")),
                                     QKeySequence(Qt::Key_Plus), QKeySequence(Qt::Key_Equal)});
        connect(zoomInAction, &QAction::triggered, this, [this, zoomTo]() { zoomTo(m_previewWidget->zoomPercent() + 20); });

        auto* zoomOutAction = viewMenu->addAction(tr("Zoom &Out"));
        zoomOutAction->setShortcuts({QKeySequence::ZoomOut, QKeySequence(Qt::Key_Minus)});
        connect(zoomOutAction, &QAction::triggered, this, [this, zoomTo]() { zoomTo(m_previewWidget->zoomPercent() - 20); });

        viewMenu->addSeparator();

        auto* scaleBarAction = viewMenu->addAction(tr("Show &Scale Bar"));
        scaleBarAction->setCheckable(true);
        scaleBarAction->setChecked(m_previewWidget->isScaleBarVisible());
        connect(scaleBarAction, &QAction::toggled, m_previewWidget, &PreviewWidget::setScaleBarVisible);
        connect(m_previewWidget, &PreviewWidget::scaleBarVisibilityChanged, scaleBarAction, &QAction::setChecked);

        auto* clippingAction = viewMenu->addAction(tr("Show &Saturation Warning (Hi-Lo)"));
        clippingAction->setCheckable(true);
        clippingAction->setShortcut(QKeySequence(Qt::Key_C));
        clippingAction->setChecked(m_previewWidget->isClippingWarningEnabled());
        connect(clippingAction, &QAction::toggled, m_previewWidget, &PreviewWidget::setClippingWarningEnabled);
        connect(m_previewWidget, &PreviewWidget::clippingWarningChanged, clippingAction, &QAction::setChecked);

        auto* toggleLayoutAction = viewMenu->addAction(tr("Toggle &Grid / Overlay Layout"));
        toggleLayoutAction->setShortcut(QKeySequence(Qt::Key_G));
        toggleLayoutAction->setShortcutContext(Qt::ApplicationShortcut);
        connect(toggleLayoutAction, &QAction::triggered, this, [this]()
        {
            if (isTextInput(focusWidget()))
            {
                return;
            }
            using LayerLayout = scopeone::core::ImageSceneModel::LayerLayout;
            const bool sideBySide = m_imageSceneModel->layerLayout() != LayerLayout::SideBySide;
            m_imageSceneModel->setLayerLayout(sideBySide ? LayerLayout::SideBySide : LayerLayout::Overlay);
            showStatusMessage(sideBySide ? tr("Layout: Grid Split View") : tr("Layout: Overlay Blended"), 2000);
        });
        addAction(toggleLayoutAction);

        m_toggleDimensionAction = viewMenu->addAction(tr("3D Surface View"));
        m_toggleDimensionAction->setCheckable(true);
        m_toggleDimensionAction->setShortcuts({QKeySequence(QStringLiteral("Ctrl+3")),
                                               QKeySequence(Qt::Key_D)});
        m_toggleDimensionAction->setShortcutContext(Qt::ApplicationShortcut);
        connect(m_toggleDimensionAction, &QAction::toggled, this, [this](bool enabled)
        {
            m_previewWidget->setViewDimensionMode(enabled ? PreviewWidget::ViewDimensionMode::ThreeDimensional
                                                          : PreviewWidget::ViewDimensionMode::TwoDimensional);
        });
        addAction(m_toggleDimensionAction);

        m_reset3dAction = viewMenu->addAction(tr("Reset 3D Camera"));
        connect(m_reset3dAction, &QAction::triggered, m_previewWidget, &PreviewWidget::reset3dCamera);
        m_reset3dAction->setEnabled(false);

        m_toggle3dColorbarAction = viewMenu->addAction(tr("3D Colorbar"));
        m_toggle3dColorbarAction->setCheckable(true);
        m_toggle3dColorbarAction->setChecked(m_previewWidget->isThreeDimensionalColorbarVisible());
        connect(m_toggle3dColorbarAction, &QAction::toggled,
                m_previewWidget, &PreviewWidget::setThreeDimensionalColorbarVisible);
        connect(m_previewWidget, &PreviewWidget::threeDimensionalColorbarVisibilityChanged,
                m_toggle3dColorbarAction, &QAction::setChecked);

        viewMenu->addSeparator();
        m_dockWidgetsMenu = viewMenu->addMenu(tr("&Dock Widgets"));
        m_workspacesMenu = viewMenu->addMenu(tr("&Workspaces"));
        rebuildWorkspacesMenu();
        auto* resetLayoutAction = viewMenu->addAction(tr("&Reset Layout"));
        connect(resetLayoutAction, &QAction::triggered, this, [this]()
        {
            restoreState(m_defaultWindowState, kWindowLayoutVersion);
        });

        auto* togglePreviewAction = new QAction(tr("Toggle Live Preview"), this);
        togglePreviewAction->setShortcut(QKeySequence(Qt::Key_Space));
        togglePreviewAction->setShortcutContext(Qt::ApplicationShortcut);
        connect(togglePreviewAction, &QAction::triggered, this, [this]()
        {
            if (isTextInput(focusWidget()))
            {
                return;
            }
            if (m_previewRunning)
            {
                QString error;
                if (!m_scopeonecore->stopPreview(m_currentControlTarget, &error) && !error.isEmpty())
                {
                    showStatusMessage(error, 5000);
                    qWarning().noquote() << error;
                }
            }
            else
            {
                m_scopeonecore->startPreview(m_currentControlTarget);
            }
        });
        addAction(togglePreviewAction);

        auto* snapAction = new QAction(tr("Snap"), this);
        snapAction->setShortcuts({QKeySequence(Qt::CTRL | Qt::Key_Return), QKeySequence(Qt::CTRL | Qt::Key_Enter)});
        snapAction->setShortcutContext(Qt::ApplicationShortcut);
        connect(snapAction, &QAction::triggered, this, [this]() { snap(m_currentControlTarget); });
        addAction(snapAction);

        auto* autoContrastAction = new QAction(tr("Auto Contrast"), this);
        autoContrastAction->setShortcut(QKeySequence(Qt::Key_A));
        autoContrastAction->setShortcutContext(Qt::ApplicationShortcut);
        connect(autoContrastAction, &QAction::triggered, this, [this]()
        {
            if (isTextInput(focusWidget()))
            {
                return;
            }
            const QString activeLayer = m_imageWorkspace->activeLayerKey();
            if (!activeLayer.isEmpty())
            {
                m_imageWorkspace->autoLayerLevels(activeLayer);
            }
        });
        addAction(autoContrastAction);

        // The main commands as buttons, using the actions of the menus
        m_liveAction = togglePreviewAction;
        m_liveAction->setCheckable(true);
        const auto giveIcon = [this](QAction* action, ToolIconKind kind, const QString& tip)
        {
            action->setIcon(toolIcon(kind, palette(), devicePixelRatioF(), 22));
            const QString keys = action->shortcut().toString(QKeySequence::NativeText);
            action->setToolTip(keys.isEmpty() ? tip : QStringLiteral("%1 (%2)").arg(tip, keys));
        };
        giveIcon(m_openImageAction, ToolIconKind::Open, tr("Open Image"));
        giveIcon(togglePreviewAction, ToolIconKind::Live, tr("Live preview"));
        giveIcon(snapAction, ToolIconKind::Snap, tr("Snap an image"));
        m_recordAction = new QAction(tr("Record"), this);
        m_recordAction->setCheckable(true);
        giveIcon(m_recordAction, ToolIconKind::Record, tr("Start or stop recording"));
        connect(m_recordAction, &QAction::triggered, this, [this]() { m_recordingWidget->toggleRecording(); });
        giveIcon(autoContrastAction, ToolIconKind::Contrast, tr("Auto contrast"));
        // An action that runs an operation on the camera in control and cancels it while it runs. The
        // parameters may be none, when the user canceled a dialog; the result becomes the status message.
        using OperationStatus = scopeone::core::ScopeOneCore::OperationStatus;
        const auto operationAction = [this](const QString& text, const QString& operation,
                                            std::function<std::optional<QJsonObject>()> parameters,
                                            std::function<QString(const QJsonObject&)> result)
        {
            auto* action = new QAction(text, this);
            action->setCheckable(true);
            connect(action, &QAction::triggered, this, [this, action, text, operation, parameters](bool start)
            {
                if (!start)
                {
                    m_scopeonecore->cancelOperation();
                    return;
                }
                std::optional<QJsonObject> values = parameters();
                if (!values)
                {
                    action->setChecked(false);
                    return;
                }
                if (m_currentControlTarget.compare(QStringLiteral("All"), Qt::CaseInsensitive) != 0)
                {
                    values->insert(QStringLiteral("cameraId"), m_currentControlTarget);
                }
                QString error;
                if (!m_scopeonecore->startOperation(operation, *values, &error))
                {
                    action->setChecked(false);
                    showStatusMessage(tr("%1: %2").arg(text, error), 5000);
                }
            });
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::operationFinished, this,
                    [this, action, text, operation, result](const OperationStatus& status)
            {
                if (status.name != operation || !action->isChecked())
                {
                    return;
                }
                action->setChecked(false);
                showStatusMessage(status.state == scopeone::core::ScopeOneCore::OperationState::Completed
                                      ? result(status.result)
                                      : tr("%1: %2").arg(text, status.message),
                                  5000);
            });
            return action;
        };
        const auto noParameters = []() { return std::optional<QJsonObject>(QJsonObject{}); };
        auto* autofocusAction = operationAction(tr("Autofocus"), QStringLiteral("autofocus"), noParameters,
                                                [this](const QJsonObject& result)
        {
            const QString z = QString::number(result.value(QStringLiteral("z")).toDouble(), 'f', 2);
            return result.value(QStringLiteral("atEdge")).toBool()
                ? tr("Focused at z %1 um, the edge of the range; the focus may lie outside it").arg(z)
                : tr("Focused at z %1 um").arg(z);
        });
        giveIcon(autofocusAction, ToolIconKind::Autofocus, tr("Autofocus: sweep the focus and move to the sharpest z"));
        auto* autoExposureAction = operationAction(tr("Auto Exposure"), QStringLiteral("auto_exposure"), noParameters,
                                                   [this](const QJsonObject& result)
        {
            const QString exposure = QString::number(result.value(QStringLiteral("exposureMs")).toDouble(), 'f', 2);
            if (result.value(QStringLiteral("saturated")).toBool())
                return tr("Exposure %1 ms, still saturated at the shortest exposure").arg(exposure);
            if (result.value(QStringLiteral("atMaxExposure")).toBool())
                return tr("Exposure %1 ms, the longest allowed; the image stays dim").arg(exposure);
            return tr("Exposure %1 ms, brightest pixels at %2 % of full scale")
                .arg(exposure)
                .arg(100.0 * result.value(QStringLiteral("fractionOfFullScale")).toDouble(), 0, 'f', 0);
        });
        giveIcon(autoExposureAction, ToolIconKind::AutoExposure,
                 tr("Auto exposure: set the exposure so the brightest pixels reach 70 % of full scale"));
        auto* driftReferenceAction = operationAction(tr("Set Drift Reference"), QStringLiteral("correct_drift"),
                                                     []() { return std::optional<QJsonObject>(
                                                            QJsonObject{{QStringLiteral("newReference"), true}}); },
                                                     [this](const QJsonObject&) { return tr("Drift reference kept"); });
        auto* correctDriftAction = operationAction(tr("Correct Drift"), QStringLiteral("correct_drift"), noParameters,
                                                   [this](const QJsonObject& result)
        {
            if (result.value(QStringLiteral("reference")).toBool())
                return tr("No reference yet: this frame is now the drift reference");
            return tr("Moved the stage by %1, %2 um")
                .arg(result.value(QStringLiteral("dxUm")).toDouble(), 0, 'f', 2)
                .arg(result.value(QStringLiteral("dyUm")).toDouble(), 0, 'f', 2);
        });
        // Asks where the averaged frame goes, in the folder of the last one
        const auto backgroundParameters = [this](bool dark)
        {
            return [this, dark]() -> std::optional<QJsonObject>
            {
                QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
                const QString folder = settings.value(QStringLiteral("backgroundFolder"), QDir::homePath()).toString();
                const QString file = QFileDialog::getSaveFileName(
                    this, dark ? tr("Save Dark Frame") : tr("Save Flat Field"),
                    QDir(folder).filePath(dark ? QStringLiteral("dark.tif") : QStringLiteral("flat.tif")),
                    tr("TIFF (*.tif *.tiff)"));
                if (file.isEmpty())
                    return std::nullopt;
                settings.setValue(QStringLiteral("backgroundFolder"), QFileInfo(file).absolutePath());
                return QJsonObject{{QStringLiteral("file"), file}, {QStringLiteral("dark"), dark}};
            };
        };
        const auto backgroundResult = [this](const QJsonObject& result)
        {
            return tr("Saved the mean of %1 frames, %2 counts on average, to %3")
                .arg(result.value(QStringLiteral("frames")).toInt())
                .arg(result.value(QStringLiteral("mean")).toDouble(), 0, 'f', 1)
                .arg(result.value(QStringLiteral("file")).toString());
        };
        auto* darkFrameAction = operationAction(tr("Acquire Dark Frame..."), QStringLiteral("acquire_background"),
                                                backgroundParameters(true), backgroundResult);
        auto* flatFieldAction = operationAction(tr("Acquire Flat Field..."), QStringLiteral("acquire_background"),
                                                backgroundParameters(false), backgroundResult);
        // A center that fails, without calibration for one, says why
        connect(m_scopeonecore, &scopeone::core::ScopeOneCore::operationFinished, this, [this](const OperationStatus& status)
        {
            if (status.name == QStringLiteral("center")
                && status.state != scopeone::core::ScopeOneCore::OperationState::Completed)
            {
                showStatusMessage(tr("Center: %1").arg(status.message), 5000);
            }
        });
        auto* haltAction = new QAction(tr("Halt"), this);
        haltAction->setShortcut(QKeySequence(Qt::SHIFT | Qt::Key_Escape));
        haltAction->setShortcutContext(Qt::ApplicationShortcut);
        giveIcon(haltAction, ToolIconKind::Halt,
                 tr("Halt: stop acquisition and turn the light off; API clients may acquire again after the reset"));
        connect(haltAction, &QAction::triggered, this,
                [this]() { m_scopeonecore->halt(tr("The operator halted ScopeOne")); });
        addAction(haltAction);
        auto* mainToolBar = addToolBar(tr("Main"));
        mainToolBar->setObjectName(QStringLiteral("MainToolBar"));
        mainToolBar->setMovable(false);
        mainToolBar->setFloatable(false);
        mainToolBar->setToolButtonStyle(Qt::ToolButtonIconOnly);
        mainToolBar->setIconSize(QSize(22, 22));
        mainToolBar->addAction(m_openImageAction);
        mainToolBar->addSeparator();
        mainToolBar->addAction(togglePreviewAction);
        mainToolBar->addAction(snapAction);
        mainToolBar->addAction(autofocusAction);
        mainToolBar->addAction(autoExposureAction);
        mainToolBar->addAction(m_recordAction);
        mainToolBar->addSeparator();
        mainToolBar->addAction(autoContrastAction);

        // The selection tools and the controls of the view share this row, so the viewer needs none of its own
        mainToolBar->addSeparator();
        m_imageWorkspace->moveViewerControlsTo(mainToolBar);
        // Halt sits apart at the right end, where it is found at once and not hit for Record
        auto* haltSpacer = new QWidget(mainToolBar);
        haltSpacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        mainToolBar->addWidget(haltSpacer);
        mainToolBar->addAction(haltAction);
        qobject_cast<QToolButton*>(mainToolBar->widgetForAction(haltAction))
            ->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);


        // Saving or copying what the viewer shows
        auto* saveViewAction = new QAction(tr("Save View as Image..."), this);
        connect(saveViewAction, &QAction::triggered, this, [this]()
        {
            const QString path = QFileDialog::getSaveFileName(this, tr("Save View"), QStringLiteral("view.png"),
                                                              tr("PNG image (*.png);;TIFF image (*.tif)"));
            if (!path.isEmpty() && m_previewWidget->grabFramebuffer().save(path))
            {
                showStatusMessage(tr("Saved %1").arg(QFileInfo(path).fileName()), 4000);
            }
        });
        auto* copyViewAction = new QAction(tr("Copy View to Clipboard"), this);
        connect(copyViewAction, &QAction::triggered, this, [this]()
        {
            QGuiApplication::clipboard()->setImage(m_previewWidget->grabFramebuffer());
            showStatusMessage(tr("Copied the view"), 3000);
        });
        m_viewExportActions = {saveViewAction, copyViewAction};

        auto* toolsMenu = menuBar()->addMenu(tr("&Tools"));
        connect(toolsMenu->addAction(tr("Hardware Configuration...")), &QAction::triggered,
                this, [this]() { openHardwareConfiguration(); });
        toolsMenu->addSeparator();
        toolsMenu->addActions({autofocusAction, autoExposureAction});
        toolsMenu->addSeparator();
        toolsMenu->addActions({driftReferenceAction, correctDriftAction});
        toolsMenu->addSeparator();
        toolsMenu->addActions({darkFrameAction, flatFieldAction});
        toolsMenu->addSeparator();
        connect(m_previewWidget, &PreviewWidget::analysisToolChanged, this, [this](PreviewWidget::AnalysisTool tool)
        {
            for (const AnalysisToolSpec& spec : analysisToolSpecs())
            {
                if (spec.tool == tool)
                {
                    showStatusMessage(QString::fromLatin1(spec.tip), 0);
                }
            }
        });
        connect(m_previewWidget, &PreviewWidget::contextMenuRequested, this, [this](const QPoint& globalPosition)
        {
            QMenu menu(this);
            // Brings the clicked pixel of a camera image to the centre with the center operation, which
            // needs the transform that Calibrate in Tools > Scale measures
            PreviewWidget::PreviewInteractionTarget target;
            if (m_previewWidget->interactionTargetAt(m_previewWidget->mapFromGlobal(globalPosition), target, {}, true)
                && m_scopeonecore->cameraIds().contains(target.sourceId))
            {
                connect(menu.addAction(tr("Center Here")), &QAction::triggered, this, [this, target]()
                {
                    QString error;
                    if (!m_scopeonecore->startOperation(QStringLiteral("center"),
                                                        {{QStringLiteral("cameraId"), target.sourceId},
                                                         {QStringLiteral("x"), target.imagePos.x()},
                                                         {QStringLiteral("y"), target.imagePos.y()}},
                                                        &error))
                    {
                        showStatusMessage(tr("Center: %1").arg(error), 5000);
                    }
                });
                menu.addSeparator();
            }
            menu.addActions(m_viewExportActions);
            menu.exec(globalPosition);
        });
        m_toolRegistry->populateMenu(toolsMenu, this);
        toolsMenu->addSeparator();
        auto* driversAction = toolsMenu->addAction(tr("&Drivers..."));
        connect(driversAction, &QAction::triggered, this, [this]()
        {
            DriversDialog(this).exec();
        });
        auto* settingsAction = toolsMenu->addAction(tr("&Settings..."));
        connect(settingsAction, &QAction::triggered,
                this, &MainWindow::openSettingsDialog);

        auto* helpMenu = menuBar()->addMenu(tr("&Help"));
        auto* reportProblemAction = helpMenu->addAction(tr("Report a &Problem..."));
        connect(reportProblemAction, &QAction::triggered, this, []() {
            QDesktopServices::openUrl(QUrl(QStringLiteral(
                "https://github.com/Experimental-Microscopy-Lab/ScopeOne/issues")));
        });
        helpMenu->addSeparator();
        auto* checkUpdatesAction = helpMenu->addAction(tr("Check for &Updates..."));
        connect(checkUpdatesAction, &QAction::triggered, this, [this]() { checkForUpdates(true); });
        auto* updatesAtStartupAction = helpMenu->addAction(tr("Check for Updates at &Startup"));
        updatesAtStartupAction->setCheckable(true);
        {
            QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
            updatesAtStartupAction->setChecked(
                settings.value(QStringLiteral("Updates/checkAtStartup"), true).toBool());
        }
        connect(updatesAtStartupAction, &QAction::toggled, this, [](bool checked)
        {
            QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
            settings.setValue(QStringLiteral("Updates/checkAtStartup"), checked);
        });
        helpMenu->addSeparator();
        auto* aboutQtAction = helpMenu->addAction(tr("About &Qt"));
        connect(aboutQtAction, &QAction::triggered, qApp, &QApplication::aboutQt);
        auto* aboutAction = helpMenu->addAction(tr("&About ScopeOne"));
        connect(aboutAction, &QAction::triggered,
                this, [this]() { AboutDialog::showAbout(this); });

        // A search field for the commands of all menus at the right end of the menu bar, like the
        // search of ImageJ. L or Ctrl+K focuses it.
        auto* commandSearch = new CommandSearchBox(menuBar(), menuBar());
        menuBar()->setCornerWidget(commandSearch, Qt::TopRightCorner);
        auto* searchAction = new QAction(tr("Search Commands"), this);
        searchAction->setShortcuts({QKeySequence(Qt::Key_L), QKeySequence(QStringLiteral("Ctrl+K"))});
        searchAction->setShortcutContext(Qt::ApplicationShortcut);
        connect(searchAction, &QAction::triggered, this, [this, commandSearch]()
        {
            if (isTextInput(focusWidget()))
            {
                return;
            }
            commandSearch->activate();
        });
        addAction(searchAction);
    }

    // Create the camera control dock
    void MainWindow::setupDeviceControl()
    {
        m_deviceControlWidget = new DeviceControlWidget(m_scopeonecore, this);
        m_deviceControlWidget->setImageWorkspace(m_imageWorkspace);
        m_deviceControlWidget->setPreviewWidget(m_previewWidget);
        const auto showFailure = [this](const QString& message)
        {
            showStatusMessage(message, 5000);
            qWarning().noquote() << message;
        };
        connect(m_deviceControlWidget, &DeviceControlWidget::stageMoveFailed, this, showFailure);
        connect(m_deviceControlWidget, &DeviceControlWidget::lightSourceFailed, this, showFailure);
        connect(m_deviceControlWidget, &DeviceControlWidget::lightSourceEditRequested, this, [this]() { openHardwareConfiguration(true); });
    }

    // Create the image inspection dock
    void MainWindow::setupInspect()
    {
        m_inspectWidget = new InspectWidget(m_scopeonecore, m_imageWorkspace, this);
    }

    // Create the processing module dock
    void MainWindow::setupImageProcessing()
    {
        m_imageProcessingWidget = new ImageProcessingWidget(m_scopeonecore, this);
        connect(m_imageProcessingWidget, &ImageProcessingWidget::problem, this, &MainWindow::notifyError);

        // The right side docks share one tab group, which starts on Control
        const auto addRightDock = [this](const QString& title, const QString& objectName, QWidget* widget)
        {
            auto* dock = new QDockWidget(title, this);
            dock->setObjectName(objectName);
            dock->setWidget(widget);
            dock->setAllowedAreas(Qt::RightDockWidgetArea);
            if (m_controlDockWidget)
            {
                tabifyDockWidget(m_controlDockWidget, dock);
            }
            else
            {
                addDockWidget(Qt::RightDockWidgetArea, dock);
            }
            return dock;
        };
        m_controlDockWidget = addRightDock(tr("Control"), QStringLiteral("ControlDock"),
                                           m_deviceControlWidget->hardwareControlsWidget());
        m_viewDockWidget = addRightDock(tr("View"), QStringLiteral("ViewDock"),
                                        m_deviceControlWidget->imageControlsWidget());
        m_analyzeDockWidget = addRightDock(tr("Analyze"), QStringLiteral("AnalyzeDock"), m_inspectWidget);
        m_processDockWidget = addRightDock(tr("Process"), QStringLiteral("ProcessDock"), m_imageProcessingWidget);
        m_consoleWidget = new ConsoleWidget(this);
        m_consoleDockWidget = addRightDock(tr("Console"), QStringLiteral("ConsoleDock"), m_consoleWidget);
        m_controlDockWidget->raise();
    }

    // Create the device property and config preset dock
    void MainWindow::setupPropertyBrowser()
    {
        m_propertyDockWidget = new QDockWidget(tr("Properties"), this);
        m_propertyDockWidget->setObjectName(QStringLiteral("PropertiesDock"));
        m_propertyDockWidget->setAllowedAreas(Qt::LeftDockWidgetArea);

        m_propertyBrowser = new DevicePropertyWidget(m_scopeonecore, this);
        m_configPresetWidget = new ConfigPresetWidget(m_scopeonecore, this);

        m_propertyDockWidget->setWidget(m_propertyBrowser);
        addDockWidget(Qt::LeftDockWidgetArea, m_propertyDockWidget);

        m_configPresetDockWidget = new QDockWidget(tr("Configs"), this);

        m_configPresetDockWidget->setObjectName(QStringLiteral("ConfigsDock"));
        m_configPresetDockWidget->setWidget(m_configPresetWidget);
        m_configPresetDockWidget->setAllowedAreas(Qt::LeftDockWidgetArea);
    }

    // Create the recording control dock
    void MainWindow::setupRecording()
    {
        m_recordingDockWidget = new QDockWidget(tr("Recording"), this);
        m_recordingDockWidget->setObjectName(QStringLiteral("RecordingDock"));
        m_recordingDockWidget->setAllowedAreas(Qt::LeftDockWidgetArea);

        m_recordingWidget = new RecordingWidget(m_scopeonecore, this);
        m_recordingDockWidget->setWidget(m_recordingWidget);

        addDockWidget(Qt::LeftDockWidgetArea, m_recordingDockWidget);
        splitDockWidget(m_propertyDockWidget, m_recordingDockWidget, Qt::Vertical);
    }

    // Create the image gallery dock
    void MainWindow::setupImageGallery()
    {
        m_imageGalleryDockWidget = new QDockWidget(tr("Image Gallery"), this);
        m_imageGalleryDockWidget->setObjectName(QStringLiteral("ImageGalleryDock"));
        m_imageGalleryDockWidget->setAllowedAreas(Qt::LeftDockWidgetArea);
        m_imageGalleryDockWidget->setFeatures(QDockWidget::DockWidgetMovable |
            QDockWidget::DockWidgetFloatable |
            QDockWidget::DockWidgetClosable);

        m_imageGalleryWidget = new ImageGalleryWidget(m_scopeonecore, this);
        m_imageGalleryDockWidget->setWidget(m_imageGalleryWidget);

        addDockWidget(Qt::LeftDockWidgetArea, m_configPresetDockWidget);
        tabifyDockWidget(m_propertyDockWidget, m_configPresetDockWidget);
        addDockWidget(Qt::LeftDockWidgetArea, m_imageGalleryDockWidget);
        tabifyDockWidget(m_propertyDockWidget, m_imageGalleryDockWidget);
        m_propertyDockWidget->raise();
    }

    // Close the modal configuration progress dialog if present
    void MainWindow::closeLoadConfigProgress()
    {
        if (!m_loadConfigProgress)
        {
            return;
        }

        m_loadConfigProgress->close();
        m_loadConfigProgress->deleteLater();
        m_loadConfigProgress = nullptr;
    }

    // Shows live raw camera layers in the shared preview
    void MainWindow::showLivePreview()
    {
        const QStringList cameraIds = m_scopeonecore->cameraIds();
        if (cameraIds.isEmpty())
        {
            showStatusMessage(tr("No live camera available"), 5000);
            return;
        }

        m_scopeonecore->imageWorkspace()->setActiveDocument({});

        m_scopeonecore->clearStaticFrames();

        // All, and a target that is no camera, show every camera
        if (cameraIds.contains(m_currentControlTarget))
        {
            m_imageWorkspace->setVisibleLayers(
                {scopeone::core::ScopeOneCore::rawLayerKey(m_currentControlTarget)});
            return;
        }
        m_imageWorkspace->setVisibleLayers(rawLayerKeys(cameraIds), cameraIds.size() > 1);
    }

    // Switch the active camera target and preview selection
    void MainWindow::updateControlTarget(const QString& target)
    {
        // Keep preview on the chosen target
        m_currentControlTarget = target;
        showLivePreview();
        if (target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0)
        {
            return;
        }

        // Keep only one live preview
        for (const QString& id : m_scopeonecore->cameraIds())
        {
            if (id != target)
            {
                m_scopeonecore->stopPreview(id);
                m_scopeonecore->clearLiveFrames(id);
            }
        }
    }

    // Rebuild the view menu from current dock widgets
    void MainWindow::updateDockWidgetMenu()
    {
        m_dockWidgetsMenu->clear();
        const auto addDock = [this](QDockWidget* dockWidget, const QString& label)
        {
            QAction* action = dockWidget->toggleViewAction();
            action->setText(label);
            m_dockWidgetsMenu->addAction(action);
        };

        addDock(m_propertyDockWidget, QStringLiteral("Properties"));
        addDock(m_configPresetDockWidget, QStringLiteral("Configs"));
        addDock(m_recordingDockWidget, QStringLiteral("Recording"));
        addDock(m_imageGalleryDockWidget, QStringLiteral("Image Gallery"));
        addDock(m_controlDockWidget, QStringLiteral("Control"));
        addDock(m_viewDockWidget, QStringLiteral("View"));
        addDock(m_analyzeDockWidget, QStringLiteral("Analyze"));
        addDock(m_processDockWidget, QStringLiteral("Process"));
        addDock(m_consoleDockWidget, QStringLiteral("Console"));
    }

    // Restore the saved window geometry and dock layout
    void MainWindow::restoreWindowLayout()
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        restoreGeometry(settings.value(QStringLiteral("MainWindow/geometry")).toByteArray());
        const QByteArray savedState = settings.value(QStringLiteral("MainWindow/state")).toByteArray();

        // Dock sizes are only valid once the window is shown, so capture the default layout then
        QTimer::singleShot(0, this, [this, savedState]()
        {
            m_defaultWindowState = saveState(kWindowLayoutVersion);
            restoreState(savedState, kWindowLayoutVersion);
        });
    }

    // Save the window geometry and dock layout for the next launch
    void MainWindow::saveWindowLayout() const
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        settings.setValue(QStringLiteral("MainWindow/geometry"), saveGeometry());
        settings.setValue(QStringLiteral("MainWindow/state"), saveState(kWindowLayoutVersion));
    }

    // Push loaded camera ids into every dependent panel
    void MainWindow::applyLoadedCameraState(const QStringList& cameraIds)
    {
        m_previewWidget->setAvailableCameraIds(cameraIds);
        m_deviceControlWidget->setControlTargets(cameraIds, m_scopeonecore->configuredCamera());
        m_deviceControlWidget->onCameraInitialized(true);
        m_inspectWidget->setAvailableCameras(cameraIds);
        m_inspectWidget->onCameraInitialized(true);

        m_imageWorkspace->setVisibleLayers(rawLayerKeys(cameraIds), cameraIds.size() > 1);

        m_recordingWidget->setAvailableCameras(cameraIds);
        m_toolRegistry->updateActions();
    }

    // Synchronizes camera lists and UI state based on available devices
    void MainWindow::syncCameraState()
    {
        const QStringList cameraIds = m_scopeonecore->cameraIds();
        if (cameraIds.isEmpty())
        {
            applyNoCameraState();
        }
        else
        {
            applyLoadedCameraState(cameraIds);
        }
    }

    // Clear preview and panel state when no camera is available
    void MainWindow::applyNoCameraState()
    {
        m_previewWidget->setAvailableCameraIds({});
        setStatusIndicator(m_statusPreviewLabel,
                           tr("Preview: Idle"),
                           tr("Preview is idle (click to start)"),
                           QColor::fromRgb(kStatusIdleColor));
        clearCursorStatus();
        m_deviceControlWidget->setControlTargets({});
        m_deviceControlWidget->onCameraInitialized(false);
        m_inspectWidget->setAvailableCameras({});
        m_inspectWidget->onCameraInitialized(false);

        m_recordingWidget->setAvailableCameras({});
        m_toolRegistry->updateActions();
    }

    // Refresh panels that mirror device state
    void MainWindow::refreshDevicePanels(bool fromCache)
    {
        m_propertyBrowser->refresh(fromCache);
        m_configPresetWidget->refresh();
        m_deviceControlWidget->refreshStageDevices();
    }

    // Record the application startup state in one place
    void MainWindow::logStartupSummary()
    {
        m_consoleWidget->addMessage(
            QStringLiteral("ScopeOne %1 ready, commit %2")
                .arg(QCoreApplication::applicationVersion(),
                     QStringLiteral(SCOPEONE_GIT_COMMIT)));
        m_consoleWidget->addMessage(
            QStringLiteral("Qt runtime: %1").arg(QString::fromLatin1(qVersion())));
        m_consoleWidget->addMessage(
            QStringLiteral("Application directory: %1").arg(QCoreApplication::applicationDirPath()));
        const QStringList adapterPaths = m_scopeonecore->additionalDeviceAdapterSearchPaths();
        if (!adapterPaths.isEmpty())
        {
            m_consoleWidget->addMessage(
                QStringLiteral("External device adapters: %1").arg(adapterPaths.join(QStringLiteral("; "))));
        }
        updateDimensionViewActions();
        showStatusMessage(tr("ScopeOne ready"), 3000);
    }

    void MainWindow::updateDimensionViewActions()
    {
        const bool threeDimensional =
            m_previewWidget->viewDimensionMode() == PreviewWidget::ViewDimensionMode::ThreeDimensional;
        {
            const QSignalBlocker blocker(m_toggleDimensionAction);
            m_toggleDimensionAction->setChecked(threeDimensional);
        }
        m_reset3dAction->setEnabled(threeDimensional);
        m_toggle3dColorbarAction->setEnabled(threeDimensional);
    }

    // Show one transient status message without disturbing persistent fields
    void MainWindow::showStatusMessage(const QString& message, int timeoutMs)
    {
        const QString text = message.trimmed().isEmpty() ? tr("Ready") : message;
        if (m_statusIsError)
        {
            m_statusIsError = false;
            m_statusMessageLabel->setPalette(QPalette());
            QFont normalFont = m_statusMessageLabel->font();
            normalFont.setBold(false);
            m_statusMessageLabel->setFont(normalFont);
            m_statusMessageLabel->unsetCursor();
        }
        setStatusLabelText(m_statusMessageLabel, text, text);
        if (timeoutMs > 0)
        {
            m_statusMessageTimer->start(timeoutMs);
            return;
        }
        m_statusMessageTimer->stop();
    }

    void MainWindow::setCursorStatus(const QString& text)
    {
        const QString statusText = text.trimmed().isEmpty() ? tr("X: -  Y: - | -") : text;
        // Elide long multi-layer readouts; the tooltip keeps the full text
        const int textWidth = m_statusCursorLabel->maximumWidth() - 16;
        const QString shownText = m_statusCursorLabel->fontMetrics().elidedText(statusText, Qt::ElideRight, textWidth);
        setStatusLabelText(m_statusCursorLabel, shownText, statusText);
    }

    void MainWindow::clearCursorStatus()
    {
        const QString statusText = tr("X: -  Y: - | -");
        const QString tooltip = tr("Pixel readout");
        setStatusLabelText(m_statusCursorLabel, statusText, tooltip);
    }

    // Sample the last cursor position against the newest graph frame
    void MainWindow::refreshPreviewCursorStatus()
    {
        if (m_lastPreviewMousePos.x() < 0 || m_lastPreviewMousePos.y() < 0)
        {
            return;
        }

        PreviewWidget* preview = m_previewWidget;
        const QVector<PreviewWidget::PreviewInteractionTarget> targets =
            preview->interactionTargetsAt(m_lastPreviewMousePos);
        if (targets.isEmpty())
        {
            clearCursorStatus();
            return;
        }

        const PreviewWidget::PreviewInteractionTarget& activeTarget = targets.constLast();
        const auto valueText = [this](const PreviewWidget::PreviewInteractionTarget& target)
        {
            int value = 0;
            return m_imageWorkspace->pixelValue(target.layerKey, target.imagePos, value)
                       ? QString::number(value)
                       : QStringLiteral("-");
        };

        QString msg;
        if (preview->sceneModel()->layerLayout() == scopeone::core::ImageSceneModel::LayerLayout::SideBySide)
        {
            msg = QStringLiteral("[%1] X: %2  Y: %3 | Val: %4")
                      .arg(preview->layerName(activeTarget.layerKey))
                      .arg(activeTarget.imagePos.x())
                      .arg(activeTarget.imagePos.y())
                      .arg(valueText(activeTarget));
        }
        else
        {
            QStringList values;
            values.reserve(targets.size());
            for (const auto& target : targets)
            {
                values.append(QStringLiteral("[%1]: %2")
                                  .arg(preview->layerName(target.layerKey))
                                  .arg(valueText(target)));
            }
            msg = QStringLiteral("X: %1  Y: %2 | %3")
                      .arg(activeTarget.imagePos.x())
                      .arg(activeTarget.imagePos.y())
                      .arg(values.join(QStringLiteral(" ")));
        }
        setCursorStatus(msg);
    }

    // Coalesce live cursor sampling independently of camera frame rate
    void MainWindow::schedulePreviewCursorStatusRefresh()
    {
        if (m_lastPreviewMousePos.x() >= 0
            && m_lastPreviewMousePos.y() >= 0
            && !m_cursorRefreshTimer->isActive())
        {
            m_cursorRefreshTimer->start();
        }
    }

    // Edit persistent application settings
    void MainWindow::openSettingsDialog()
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        const QString widgetStyle = settings.value(
            QStringLiteral("Appearance/Style"),
            QStringLiteral("default")).toString();
        const QString colorScheme = settings.value(
            QStringLiteral("Appearance/ColorScheme"),
            QStringLiteral("system")).toString();

        const QStringList adapterPaths = m_scopeonecore->additionalDeviceAdapterSearchPaths();
        SettingsDialog dialog(m_scopeonecore->recordingMaxPendingWriteBytes(),
                              adapterPaths.value(0),
                              widgetStyle,
                              colorScheme,
                              settings.value(QStringLiteral("Python/Interpreter")).toString(),
                              scopeone::core::LocalApiServer::accessName(m_localApiServer->access()),
                              this);
        if (dialog.exec() != QDialog::Accepted)
        {
            return;
        }

        const qint64 recordedMaxBytes = dialog.maxPendingWriteBytes();
        const QString microManagerDirectory = dialog.microManagerDirectory();
        if (!m_scopeonecore->setAdditionalDeviceAdapterSearchPaths(
                microManagerDirectory.isEmpty() ? QStringList{} : QStringList{microManagerDirectory}))
        {
            QMessageBox::warning(this,
                                 tr("Settings"),
                                 tr("The device adapter directory could not be updated."));
            return;
        }
        const QString selectedWidgetStyle = dialog.widgetStyle();
        const QString selectedColorScheme = dialog.colorScheme();
        settings.setValue(QStringLiteral("Recording/MaxPendingWriteBytes"), recordedMaxBytes);
        settings.setValue(QStringLiteral("Hardware/MicroManagerDirectory"), microManagerDirectory);
        settings.setValue(QStringLiteral("Appearance/Style"), selectedWidgetStyle);
        settings.setValue(QStringLiteral("Appearance/ColorScheme"), selectedColorScheme);
        settings.setValue(QStringLiteral("Python/Interpreter"), dialog.pythonInterpreter());
        settings.setValue(QStringLiteral("LocalApi/Access"), dialog.apiAccess());
        m_localApiServer->setAccess(*scopeone::core::LocalApiServer::accessFromName(dialog.apiAccess()));
        m_scopeonecore->setRecordingMaxPendingWriteBytes(recordedMaxBytes);
        applyWidgetStyle(selectedWidgetStyle);
        applyColorScheme(selectedColorScheme);
        showStatusMessage(
            tr("Settings updated"),
            5000);
    }

    // Open image files as workspace documents
    void MainWindow::openImageDialog()
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        const QStringList filePaths = QFileDialog::getOpenFileNames(
            this,
            tr("Open Image"),
            settings.value(QStringLiteral("LastImageDirectory"), QDir::homePath()).toString(),
            tr("Images (*.tif *.tiff *.png *.jpg *.jpeg *.bmp)"));
        if (!filePaths.isEmpty())
        {
            settings.setValue(QStringLiteral("LastImageDirectory"),
                              QFileInfo(filePaths.first()).absolutePath());
        }
        openImages(filePaths);
    }

    void MainWindow::openImages(const QStringList& filePaths)
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        QStringList recent = settings.value(QStringLiteral("RecentImages")).toStringList();
        for (const QString& filePath : filePaths)
        {
            // A file with several images asks which of them to open
            int series = -1;
            bool everySeries = false;
            const auto images = scopeone::core::ScopeOneCore::imageSeries(filePath);
            if (images.size() > 1)
            {
                QStringList items{tr("All planes as one stack"), tr("Every image on its own")};
                for (const auto& image : images)
                {
                    items << tr("%1 (%2 channels, %3 slices, %4 frames)").arg(image.name).arg(image.shape.channels)
                                 .arg(image.shape.slices).arg(image.shape.frames);
                }
                bool accepted = false;
                const QString chosen = QInputDialog::getItem(
                    this, tr("Open Image"), tr("%1 holds %2 images.").arg(QFileInfo(filePath).fileName()).arg(images.size()),
                    items, 0, false, &accepted);
                if (!accepted)
                {
                    continue;
                }
                const int position = static_cast<int>(items.indexOf(chosen));
                everySeries = position == 1;
                series = position >= 2 ? position - 2 : -1;
            }
            if (everySeries)
            {
                for (int i = 0; i < images.size(); ++i)
                {
                    m_scopeonecore->openImage(filePath, i);
                }
            }
            else
            {
                m_scopeonecore->openImage(filePath, series);
            }
            const QString absolute = QFileInfo(filePath).absoluteFilePath();
            recent.removeAll(absolute);
            recent.prepend(absolute);
        }
        settings.setValue(QStringLiteral("RecentImages"), recent.mid(0, kMaxRecentConfigurations));
        refreshRecentImagesMenu();
    }

    // Puts the welcome card in the middle of the viewer, without taking its room
    void MainWindow::placeWelcome()
    {
        const QWidget* host = m_imageWorkspace->viewerHost();
        m_welcome->adjustSize();
        const QPoint center = host->mapToGlobal(host->rect().center());
        m_welcome->move(center - QPoint(m_welcome->width() / 2, m_welcome->height() / 2));
    }

    // The welcome card lies over the viewer while nothing is open
    void MainWindow::updateWelcome()
    {
        const bool empty = m_previewWidget->availableLayerKeys().isEmpty() && m_scopeonecore->imageWorkspace()->documents().isEmpty();
        if (empty)
        {
            QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
            m_welcome->setRecent(existingFiles(settings.value(QStringLiteral("RecentImages")).toStringList()),
                                 existingFiles(settings.value(QStringLiteral("RecentConfigurations")).toStringList()));
        }
        else
        {
            m_welcomeClosed = false;
        }
        if (empty && !m_welcomeClosed)
        {
            m_welcome->show();
            placeWelcome();
        }
        else
        {
            m_welcome->hide();
        }
    }

    // Remembers the images that are open, to offer them again at the next start
    void MainWindow::saveSession()
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        QStringList titles;
        for (const auto& document : m_scopeonecore->imageWorkspace()->documents())
        {
            titles.append(document.title);
        }
        QStringList open;
        for (const QString& path : settings.value(QStringLiteral("RecentImages")).toStringList())
        {
            const QFileInfo info(path);
            if (info.isFile() && (titles.contains(info.fileName()) || titles.contains(info.completeBaseName())))
            {
                open.append(path);
            }
        }
        settings.setValue(QStringLiteral("Session/OpenImages"), open);
    }

    void MainWindow::restoreSessionPrompt()
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        const QStringList paths = settings.value(QStringLiteral("Session/OpenImages")).toStringList();
        settings.remove(QStringLiteral("Session/OpenImages"));
        if (paths.isEmpty() || !m_scopeonecore->imageWorkspace()->documents().isEmpty())
        {
            return;
        }
        const auto answer = QMessageBox::question(
            this, tr("Restore Session"),
            tr("Open the %n image(s) from the last session again?", nullptr, static_cast<int>(paths.size())));
        if (answer == QMessageBox::Yes)
        {
            openImages(paths);
        }
    }

    // Rebuild the recent images menu from persistent paths
    void MainWindow::refreshRecentImagesMenu()
    {
        m_recentImagesMenu->clear();
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        const QStringList stored = settings.value(QStringLiteral("RecentImages")).toStringList();
        const QStringList valid = existingFiles(stored);
        for (const QString& path : valid)
        {
            connect(m_recentImagesMenu->addAction(QDir::toNativeSeparators(path)), &QAction::triggered, this,
                    [this, path]() { openImages({path}); });
        }
        if (valid != stored)
        {
            settings.setValue(QStringLiteral("RecentImages"), valid);
        }
        m_recentImagesMenu->setEnabled(!valid.isEmpty());
    }

    // Display image coordinates and pixel value under the cursor
    void MainWindow::handlePreviewMousePosition(const QPoint& pos)
    {
        m_lastPreviewMousePos = pos;
        m_cursorRefreshTimer->stop();
        if (pos.x() < 0 || pos.y() < 0)
        {
            clearCursorStatus();
            return;
        }
        refreshPreviewCursorStatus();
    }

    // Apply a user drawn ROI through the core facade
    void MainWindow::handleRoiDrawn(const QString& cameraId,
                                    int x,
                                    int y,
                                    int width,
                                    int height,
                                    int sourceRoiX,
                                    int sourceRoiY)
    {
        x += sourceRoiX;
        y += sourceRoiY;

        // Backend restarts preview for ROI
        if (m_scopeonecore->setROI(cameraId, x, y, width, height))
        {
            showStatusMessage(tr("ROI applied"), 3000);
            qInfo().noquote() << QString("ROI set for %1: %2x%3 at (%4,%5)")
                                 .arg(cameraId)
                                 .arg(width)
                                 .arg(height)
                                 .arg(x)
                                 .arg(y);
        }
        else
        {
            showStatusMessage(tr("Failed to set ROI"), 5000);
            qWarning().noquote() << QString("Failed to set ROI for %1").arg(cameraId);
        }
    }

    // Apply UI state after a configuration load attempt
    void MainWindow::handleConfigurationLoadFinished(bool success,
                                                     const scopeone::core::ScopeOneCore::LoadConfigResult& result,
                                                     const QString& errorMessage)
    {
        closeLoadConfigProgress();
        m_loadConfigurationAction->setEnabled(true);
        m_unloadConfigurationAction->setEnabled(true);
        m_recentConfigurationsMenu->setEnabled(
            !m_recentConfigurationsMenu->isEmpty()
            && !m_scopeonecore->configurationOperationRunning());

        if (!success)
        {
            showError(tr("Load Failed"), tr("Failed to load configuration: %1").arg(errorMessage));
            return;
        }

        const QString configPath = m_scopeonecore->loadedConfigurationPath();
        const QStringList& cameraIds = result.cameraIds;
        const int failCount = result.failCount;
        const QString canonicalPath = QFileInfo(configPath).canonicalFilePath();
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        QStringList recentPaths = settings.value(
            QStringLiteral("RecentConfigurations")).toStringList();
        recentPaths.removeAll(canonicalPath);
        recentPaths.prepend(canonicalPath);
        recentPaths = recentPaths.mid(0, kMaxRecentConfigurations);
        settings.setValue(QStringLiteral("RecentConfigurations"), recentPaths);
        refreshRecentConfigurationsMenu();

        if (failCount > 0)
        {
            const QString failedDevices = result.failedDevices.join(QStringLiteral(", "));
            const QString warning = failedDevices.isEmpty()
                                         ? tr("%1 device(s) failed to initialize").arg(failCount)
                                         : tr("%1 device(s) failed to initialize: %2")
                                               .arg(failCount)
                                               .arg(failedDevices);
            showStatusMessage(warning, 5000);
        }

        if (!cameraIds.isEmpty())
        {
            if (failCount > 0)
            {
                showStatusMessage(
                    tr("%1 camera(s) ready, %2 device warning(s)").arg(cameraIds.size()).arg(failCount),
                    5000);
            }
            else
            {
                showStatusMessage(tr("%1 camera(s) ready").arg(cameraIds.size()), 5000);
            }
        }
        else if (result.foundCamera)
        {
            showStatusMessage(tr("No cameras were successfully initialized"), 5000);
        }
        else
        {
            showStatusMessage(tr("No camera devices in configuration"), 5000);
        }
    }

    // Apply UI state after a configuration unload attempt
    void MainWindow::handleConfigurationUnloadFinished(bool success,
                                                       const QString& errorMessage)
    {
        m_loadConfigurationAction->setEnabled(true);
        m_unloadConfigurationAction->setEnabled(true);
        if (!success)
        {
            showError(tr("Unload Failed"), tr("Failed to unload configuration: %1").arg(errorMessage));
        }
    }

    // Completes the deferred close after every gallery save finishes
    void MainWindow::handleCloseSaveFinished(
        const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
    {
        if (!m_closeSaveInProgress || !m_closePendingSessions.removeOne(session))
        {
            return;
        }

        // The progress dialog is gone once the user chose to keep the window open
        if (m_closeSaveProgress)
        {
            m_closeSaveProgress->setValue(m_closeSaveTotal - m_closePendingSessions.size());
        }
        const bool failed = !session->isSaved();
        if (!failed && !m_closePendingSessions.isEmpty())
        {
            return;
        }

        const bool closeAfterSave = m_closeAfterSave && !failed;
        m_closeSaveInProgress = false;
        m_closeAfterSave = false;
        m_closePendingSessions.clear();
        if (m_closeSaveProgress)
        {
            m_closeSaveProgress->close();
            m_closeSaveProgress->deleteLater();
            m_closeSaveProgress = nullptr;
        }
        if (failed)
        {
            notifyError(tr("Save Failed"),
                        session->saveMessage().isEmpty() ? tr("Failed to save gallery images")
                                                         : session->saveMessage());
        }
        else if (closeAfterSave)
        {
            QTimer::singleShot(0, this, &QWidget::close);
        }
    }

    // Reports the outcome of a recording or a gallery save
    void MainWindow::snap(const QString& target)
    {
        QString error;
        if (!m_recordingWidget->snap(target, &error))
        {
            showStatusMessage(tr("Snap failed: %1").arg(error), 5000);
        }
    }

    void MainWindow::showSaveResult(const scopeone::core::ScopeOneCore::RecordingSessionData& session)
    {
        const QString result = session.saveMessage();
        if (!result.isEmpty())
        {
            showStatusMessage(result, session.isSaved() ? 5000 : 8000);
        }
    }

    // Load a Micro Manager config selected by the user
    void MainWindow::loadConfigurationFromDialog()
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        QString lastConfigDir = settings.value(QStringLiteral("LastConfigDirectory"),
                                               QCoreApplication::applicationDirPath() + "/config").toString();
        if (!QDir(lastConfigDir).exists())
        {
            lastConfigDir = QCoreApplication::applicationDirPath() + "/config";
        }

        const QString fileName = QFileDialog::getOpenFileName(this,
                                                              tr("Load Configuration"),
                                                              lastConfigDir,
                                                              tr("Configuration Files (*.cfg);;All Files (*.*)"));
        if (fileName.isEmpty())
        {
            return;
        }

        settings.setValue(QStringLiteral("LastConfigDirectory"), QFileInfo(fileName).absolutePath());
        loadConfigurationPath(fileName);
    }

    // Load a configuration from a known path
    void MainWindow::openHardwareConfiguration(bool roles)
    {
        HardwareConfigurationDialog dialog(m_scopeonecore, this);
        if (roles) dialog.showRoles();
        if (dialog.exec() != QDialog::Accepted) return;
        if (dialog.reloadNeeded())
        {
            loadConfigurationPath(dialog.configurationPath());
            return;
        }
        QString error;
        if (!m_scopeonecore->reloadRoles(&error)) QMessageBox::warning(this, tr("Hardware Configuration"), error);
    }

    void MainWindow::loadConfigurationPath(const QString& configPath)
    {
        closeLoadConfigProgress();

        m_loadConfigProgress = new QProgressDialog(tr("Loading configuration..."),
                                                   QString(),
                                                   0, 0,
                                                   this);
        m_loadConfigProgress->setWindowTitle(tr("Loading"));
        m_loadConfigProgress->setWindowModality(Qt::ApplicationModal);
        m_loadConfigProgress->setCancelButton(nullptr);
        m_loadConfigProgress->setMinimumDuration(0);
        m_loadConfigProgress->setMinimumWidth(520);
        m_loadConfigProgress->setAutoClose(false);
        m_loadConfigProgress->setAutoReset(false);
        m_loadConfigProgress->show();

        showStatusMessage(tr("Loading configuration..."));
        m_loadConfigurationAction->setEnabled(false);
        m_unloadConfigurationAction->setEnabled(false);
        m_recentConfigurationsMenu->setEnabled(false);
        if (!m_scopeonecore->loadConfiguration(configPath))
        {
            handleConfigurationLoadFinished(false, {}, m_scopeonecore->configurationError());
        }
    }

    // Rebuild the recent configuration menu from persistent paths
    void MainWindow::refreshRecentConfigurationsMenu()
    {
        m_recentConfigurationsMenu->clear();

        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        const QStringList storedPaths = settings.value(
            QStringLiteral("RecentConfigurations")).toStringList();
        const QStringList validPaths = existingFiles(storedPaths);
        for (const QString& path : validPaths)
        {
            connect(m_recentConfigurationsMenu->addAction(QDir::toNativeSeparators(path)), &QAction::triggered,
                    this, [this, path]() { loadConfigurationPath(path); });
        }

        if (validPaths != storedPaths)
        {
            settings.setValue(QStringLiteral("RecentConfigurations"), validPaths);
        }
        m_recentConfigurationsMenu->setEnabled(
            !validPaths.isEmpty() && !m_scopeonecore->configurationOperationRunning());
    }

    // Confirm and unload the active device configuration
    void MainWindow::unloadConfigurationWithConfirmation()
    {
        const QMessageBox::StandardButton reply = QMessageBox::question(
            this,
            tr("Unload Configuration"),
            tr("This will unload all devices. Continue?"),
            QMessageBox::Yes | QMessageBox::No);

        if (reply == QMessageBox::Yes)
        {
            m_loadConfigurationAction->setEnabled(false);
            m_unloadConfigurationAction->setEnabled(false);
            showStatusMessage(tr("Unloading configuration..."));
            if (!m_scopeonecore->unloadConfiguration())
            {
                handleConfigurationUnloadFinished(
                    false, m_scopeonecore->configurationError());
            }
        }
    }

    // Toggle the main window between fullscreen and normal modes
    void MainWindow::setFullScreenEnabled(bool enabled)
    {
        if (enabled)
        {
            showFullScreen();
            return;
        }
        showNormal();
    }
} // namespace scopeone::ui
