#include "ImageWorkspace.h"

#include "PreviewWidget.h"
#include "scopeone/ImageSceneModel.h"
#include "scopeone/ImageWorkspace.h"

#include <QAction>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QInputDialog>
#include <QLineEdit>
#include <QSignalBlocker>
#include <QSettings>
#include <QToolBar>
#include <QToolButton>
#include <QWidgetAction>
#include <QButtonGroup>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <utility>

namespace scopeone::ui
{
    ImageWorkspace::ImageWorkspace(scopeone::core::ScopeOneCore* core,
                                   QWidget* windowParent,
                                   QObject* parent)
        : QObject(parent), m_core(core)
    {
        m_viewerHost = new QWidget(windowParent);
        m_viewerLayout = new QVBoxLayout(m_viewerHost);
        m_viewerLayout->setContentsMargins(0, 0, 0, 0);
        m_viewerLayout->setSpacing(0);

        m_viewerToolbar = new QToolBar(tr("Viewer"), m_viewerHost);
        m_viewerToolbar->setMovable(false);
        m_viewerToolbar->setFloatable(false);
        m_viewerToolbar->setToolButtonStyle(Qt::ToolButtonTextOnly);
        m_viewerLayout->addWidget(m_viewerToolbar);
        setupToolStrip();

        setupViewerToolbar();
        const int viewerToolbarHeight = m_viewerToolbar->sizeHint().height();
        m_viewerToolbar->setMinimumHeight(viewerToolbarHeight);
        m_viewerToolbar->setMaximumHeight(viewerToolbarHeight);
        auto* workspace = core->imageWorkspace();
        connect(workspace, &scopeone::core::ImageWorkspace::activeDocumentChanged,
                this, [this]()
                {
                    emit activeViewerChanged();
                    emit activeLayerChanged(activeLayerKey());
                    updateViewerToolbar();
                });
        connect(workspace, &scopeone::core::ImageWorkspace::documentFrameChanged,
                this, [this](const QString& documentId)
                {
                    if (documentId == m_core->imageWorkspace()->activeDocumentId())
                    {
                        emit activeFrameChanged();
                        updateLineProfile();
                    }
                });
    }

    ImageWorkspace::~ImageWorkspace() = default;

    QWidget* ImageWorkspace::viewerHost() const
    {
        return m_viewerHost;
    }

    // Builds the compact controls used by the active image viewer
    void ImageWorkspace::setupViewerToolbar()
    {
        m_fitToWindowAction = m_viewerToolbar->addAction(tr("Fit"));
        m_fitToWindowAction->setCheckable(true);
        m_fitToWindowAction->setToolTip(tr("Fit the image to the viewer"));
        connect(m_fitToWindowAction, &QAction::toggled, this,
                [this](bool enabled)
                {
                    m_livePreviewWidget->setFitToWindow(enabled);
                    updateViewerToolbar();
                });

        m_oneToOneAction = m_viewerToolbar->addAction(tr("1:1"));
        m_oneToOneAction->setToolTip(tr("Show the image at native pixel size"));
        connect(m_oneToOneAction, &QAction::triggered, this,
                [this]()
                {
                    PreviewWidget* preview = m_livePreviewWidget;
                    preview->setFitToWindow(false);
                    preview->setZoomPercent(100);
                });

        m_zoomCombo = new QComboBox(m_viewerToolbar);
        m_zoomCombo->setEditable(true);
        m_zoomCombo->setMinimumWidth(76);
        m_zoomCombo->setInsertPolicy(QComboBox::NoInsert);
        m_zoomCombo->addItem(tr("Fit"));
        m_zoomCombo->addItems({QStringLiteral("25%"),
                               QStringLiteral("50%"),
                               QStringLiteral("75%"),
                               QStringLiteral("100%"),
                               QStringLiteral("150%"),
                               QStringLiteral("200%"),
                               QStringLiteral("300%"),
                               QStringLiteral("400%"),
                               QStringLiteral("800%")});
        m_zoomCombo->setToolTip(tr("Choose the viewport zoom percentage"));
        m_viewerToolbar->addWidget(m_zoomCombo);
        auto applyZoomText = [this]()
        {
            PreviewWidget* preview = m_livePreviewWidget;
            const QString text = m_zoomCombo->currentText().trimmed();
            if (text.compare(QStringLiteral("Fit"), Qt::CaseInsensitive) == 0)
            {
                preview->setFitToWindow(true);
                return;
            }

            QString numericText = text;
            if (numericText.endsWith(QLatin1Char('%')))
            {
                numericText.chop(1);
            }
            bool ok = false;
            const int percent = numericText.toInt(&ok);
            if (ok)
            {
                preview->setFitToWindow(false);
                preview->setZoomPercent(percent);
            }
            updateViewerToolbar();
        };
        connect(m_zoomCombo, qOverload<int>(&QComboBox::activated), this,
                [applyZoomText](int) { applyZoomText(); });
        connect(m_zoomCombo->lineEdit(), &QLineEdit::editingFinished,
                this, applyZoomText);

        m_viewerToolbar->addSeparator();
        m_layoutCombo = new QComboBox(m_viewerToolbar);
        m_layoutCombo->addItem(tr("Grid View (G)"));
        m_layoutCombo->addItem(tr("Overlay (G)"));
        m_layoutCombo->setToolTip(tr("Choose how multiple image layers are arranged"));
        m_viewerToolbar->addWidget(m_layoutCombo);
        connect(m_layoutCombo, qOverload<int>(&QComboBox::currentIndexChanged), this,
                [this](int index)
                {
                    m_core->imageSceneModel()->setLayerLayout(
                        index == 1 ? scopeone::core::ImageSceneModel::LayerLayout::Overlay
                                   : scopeone::core::ImageSceneModel::LayerLayout::SideBySide);
                });
        m_linkAction = m_viewerToolbar->addAction(tr("Link"));
        m_linkAction->setCheckable(true);
        m_linkAction->setToolTip(tr("Zoom, move and step through the slices of all tiles of Grid View together"));
        connect(m_linkAction, &QAction::toggled, this,
                [this](bool linked)
                {
                    m_livePreviewWidget->setViewLinked(linked);
                    updateViewerToolbar();
                });

        m_viewerToolbar->addSeparator();
        m_dimensionAction = m_viewerToolbar->addAction(tr("3D Surface"));
        m_dimensionAction->setCheckable(true);
        m_dimensionAction->setToolTip(tr("Switch between flat 2D and 3D surface view"));
        connect(m_dimensionAction, &QAction::toggled, this,
                [this](bool enabled)
                {
                    m_livePreviewWidget->setViewDimensionMode(
                        enabled ? PreviewWidget::ViewDimensionMode::ThreeDimensional
                                : PreviewWidget::ViewDimensionMode::TwoDimensional);
                    updateViewerToolbar();
                });

        m_reset3dAction = m_viewerToolbar->addAction(tr("Reset 3D"));
        m_reset3dAction->setToolTip(tr("Reset the 3D camera view"));
        m_reset3dAction->setVisible(false);
        connect(m_reset3dAction, &QAction::triggered, this,
                [this]()
                {
                    m_livePreviewWidget->reset3dCamera();
                });

    }

    // Refreshes viewer controls when the active document or display state changes
    void ImageWorkspace::updateViewerToolbar()
    {
        const PreviewWidget* preview = m_livePreviewWidget;
        const auto layout = m_core->imageSceneModel()->layerLayout();
        const bool threeDimensional =
            preview->viewDimensionMode() == PreviewWidget::ViewDimensionMode::ThreeDimensional;
        m_reset3dAction->setVisible(threeDimensional);
        m_reset3dAction->setEnabled(threeDimensional);
        const bool multiLayer = m_core->imageSceneModel()->visibleLayerIds().size() > 1;
        {
            const QSignalBlocker blocker(m_fitToWindowAction);
            m_fitToWindowAction->setChecked(preview->isFitToWindow());
        }
        {
            const QSignalBlocker blocker(m_zoomCombo);
            m_zoomCombo->setEditText(
                preview->isFitToWindow()
                    ? tr("Fit")
                    : QStringLiteral("%1%").arg(preview->zoomPercent()));
        }
        {
            const QSignalBlocker blocker(m_layoutCombo);
            m_layoutCombo->setCurrentIndex(
                layout == scopeone::core::ImageSceneModel::LayerLayout::Overlay ? 1 : 0);
        }
        {
            const QSignalBlocker blocker(m_linkAction);
            m_linkAction->setChecked(preview->isViewLinked());
            m_linkAction->setEnabled(
                multiLayer && layout == scopeone::core::ImageSceneModel::LayerLayout::SideBySide);
        }
        {
            const QSignalBlocker blocker(m_dimensionAction);
            m_dimensionAction->setChecked(threeDimensional);
        }
    }

    // Moves the selection tools and the controls of the view into a toolbar of the window, so that the
    // viewer needs no row or column of its own
    void ImageWorkspace::moveViewerControlsTo(QToolBar* target)
    {
        for (const auto& entry : std::as_const(m_toolStripButtons))
        {
            target->addWidget(entry.first);
        }
        m_toolStrip->hide();
        target->addSeparator();
        const QList<QAction*> actions = m_viewerToolbar->actions();
        for (QAction* action : actions)
        {
            m_viewerToolbar->removeAction(action);
            target->addAction(action);
            if (!qobject_cast<QWidgetAction*>(action))
            {
                if (auto* button = qobject_cast<QToolButton*>(target->widgetForAction(action)))
                {
                    button->setToolButtonStyle(Qt::ToolButtonTextOnly);
                }
            }
        }
        m_viewerToolbar->hide();
    }

    void ImageWorkspace::setupToolStrip()
    {
        m_toolStrip = new QWidget(m_viewerHost);
        auto* layout = new QVBoxLayout(m_toolStrip);
        layout->setContentsMargins(3, 6, 3, 6);
        layout->setSpacing(2);
        auto* group = new QButtonGroup(m_toolStrip);
        group->setExclusive(true);
        for (const AnalysisToolSpec& spec : analysisToolSpecs())
        {
            auto* button = new QToolButton(m_toolStrip);
            button->setCheckable(true);
            button->setAutoRaise(true);
            button->setIconSize(QSize(20, 20));
            button->setFixedSize(28, 28);
            button->setToolTip(QString::fromLatin1(spec.tip));
            button->setIcon(toolIcon(spec.icon, m_toolStrip->palette(), m_toolStrip->devicePixelRatioF()));
            group->addButton(button);
            layout->addWidget(button);
            m_toolStripButtons.append({button, static_cast<int>(spec.tool)});
            connect(button, &QToolButton::clicked, this, [this, tool = spec.tool]()
            {
                m_livePreviewWidget->setAnalysisTool(tool);
            });
        }
        m_toolStripButtons.first().first->setChecked(true);
        layout->addStretch(1);
    }

    void ImageWorkspace::setLiveViewer(PreviewWidget* previewWidget)
    {
        m_livePreviewWidget = previewWidget;
        // The selection tools stand beside the image, as in ImageJ
        auto* viewerRow = new QHBoxLayout;
        viewerRow->setContentsMargins(0, 0, 0, 0);
        viewerRow->setSpacing(0);
        viewerRow->addWidget(m_toolStrip);
        viewerRow->addWidget(previewWidget, 1);
        m_viewerLayout->addLayout(viewerRow, 1);
        connectViewer(previewWidget);
        m_liveLayerKey = previewWidget->visibleLayerKeys().value(0);
        updateViewerToolbar();
    }

    void ImageWorkspace::setVisibleLayers(const QStringList& layerKeys, bool sideBySide)
    {
        auto* workspace = m_core->imageWorkspace();
        QString documentId;
        for (const QString& layerKey : layerKeys)
        {
            documentId = workspace->documentForLayer(layerKey).id;
            if (!documentId.isEmpty())
            {
                break;
            }
        }
        workspace->setActiveDocument(documentId);

        m_core->imageSceneModel()->setVisibleLayers(layerKeys);
        syncActiveLayer();
        m_core->imageSceneModel()->setLayerLayout(sideBySide
                                        ? scopeone::core::ImageSceneModel::LayerLayout::SideBySide
                                        : scopeone::core::ImageSceneModel::LayerLayout::Overlay);
    }

    scopeone::core::ImageSceneModel* ImageWorkspace::activeSceneModel() const
    {
        return m_core->imageSceneModel();
    }

    PreviewWidget* ImageWorkspace::activePreviewWidget() const
    {
        return m_livePreviewWidget;
    }

    scopeone::core::ImageFrame ImageWorkspace::frameForLayer(const QString& layerKey) const
    {
        return m_core->graphFrame(layerKey);
    }

    bool ImageWorkspace::histogram(
        const QString& layerKey,
        scopeone::core::ScopeOneCore::HistogramStats& stats) const
    {
        return m_core->getLayerHistogram(layerKey, stats);
    }

    void ImageWorkspace::requestHistogram(const QString& layerKey)
    {
        m_core->setActiveHistogramLayer(layerKey);
    }

    bool ImageWorkspace::autoLayerLevels(const QString& layerKey)
    {
        return m_core->autoLayerLevels(layerKey);
    }

    bool ImageWorkspace::fullLayerLevels(const QString& layerKey)
    {
        return m_core->fullLayerLevels(layerKey);
    }

    bool ImageWorkspace::setLayerAutoStretchEnabled(const QString& layerKey, bool enabled)
    {
        return m_core->setLayerAutoStretchEnabled(layerKey, enabled);
    }

    bool ImageWorkspace::layerAutoStretchEnabled(const QString& layerKey) const
    {
        return m_core->imageSceneModel()->layerAutoStretchEnabled(layerKey);
    }

    bool ImageWorkspace::lineProfile(const QString& layerKey,
                                     const QPoint& start,
                                     const QPoint& end,
                                     QVector<int>& values) const
    {
        return m_core->getLineProfile(layerKey, start, end, values);
    }

    bool ImageWorkspace::pixelValue(const QString& layerKey, const QPoint& point, int& value) const
    {
        return m_core->graphPixelValue(layerKey, point, value);
    }

    double ImageWorkspace::pixelSizeUm(const QString& layerKey) const
    {
        const auto* workspace = m_core->imageWorkspace();
        const auto document = workspace->documentForLayer(layerKey);
        if (!document.isValid())
        {
            return m_core->cameraPixelSizeUm(
                scopeone::core::ScopeOneCore::sourceIdFromLayerKey(layerKey));
        }
        return workspace->documentSession(document.id)->cameraPixelSizeUm(document.cameraId);
    }

    QString ImageWorkspace::activeLayerKey() const
    {
        // A hidden layer stays the active one, so that showing or hiding it does not move the
        // selection. Another layer takes over only when this one is gone.
        const auto* scene = m_core->imageSceneModel();
        if (scene->layerIds().contains(m_liveLayerKey))
        {
            return m_liveLayerKey;
        }
        return scene->visibleLayerIds().value(0);
    }

    void ImageWorkspace::setActiveLayerKey(const QString& layerKey)
    {
        const QString normalizedLayerKey = layerKey.trimmed();
        const QString previousLayerKey = activeLayerKey();
        auto* workspace = m_core->imageWorkspace();
        const QString documentId = workspace->documentForLayer(normalizedLayerKey).id;
        if (!documentId.isEmpty())
        {
            workspace->setActiveDocument(documentId);
            m_liveLayerKey = normalizedLayerKey;
        }
        else if (m_core->imageSceneModel()->layerIds().contains(normalizedLayerKey))
        {
            workspace->setActiveDocument({});
            m_liveLayerKey = normalizedLayerKey;
        }
        m_livePreviewWidget->setActiveLayerKey(normalizedLayerKey);
        if (previousLayerKey != normalizedLayerKey)
        {
            emit activeLayerChanged(normalizedLayerKey);
        }
        updateViewerToolbar();
    }

    // Moves the active layer to a visible one when it was removed
    void ImageWorkspace::syncActiveLayer()
    {
        scopeone::core::ImageSceneModel* scene = m_core->imageSceneModel();
        const QString previousLayerKey = activeLayerKey();
        if (!scene->layerIds().contains(m_liveLayerKey))
        {
            m_liveLayerKey = scene->visibleLayerIds().value(0);
        }

        updateViewerToolbar();
        if (previousLayerKey != activeLayerKey())
        {
            emit activeLayerChanged(activeLayerKey());
        }
    }

    bool askSaveOptions(QWidget* parent,
                        const QString& defaultName,
                        core::ScopeOneCore::RecordingSaveOptions& options)
    {
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        const QString lastSaveDirectory = settings.value(
            QStringLiteral("LastSaveDirectory"), QDir::homePath()).toString();
        const QString saveDir = QFileDialog::getExistingDirectory(
            parent,
            QObject::tr("Select Dataset Folder"),
            QDir(lastSaveDirectory).exists() ? lastSaveDirectory : QDir::homePath());
        if (saveDir.isEmpty())
        {
            return false;
        }
        settings.setValue(QStringLiteral("LastSaveDirectory"), saveDir);
        bool accepted = false;
        QString baseName = QInputDialog::getText(parent,
                                                 QObject::tr("Save Image Dataset As"),
                                                 QObject::tr("Dataset name and optional format suffix"),
                                                 QLineEdit::Normal,
                                                 defaultName + QStringLiteral(".ome.tiff"),
                                                 &accepted)
                               .trimmed();
        if (!accepted || baseName.isEmpty())
        {
            return false;
        }
        static const std::pair<QLatin1StringView, core::RecordingFormat> suffixes[]{
            {QLatin1StringView(".ome.tiff"), core::RecordingFormat::OmeTiff},
            {QLatin1StringView(".ome.zarr"), core::RecordingFormat::OmeZarr},
            {QLatin1StringView(".tiff"), core::RecordingFormat::Tiff},
            {QLatin1StringView(".bin"), core::RecordingFormat::Binary}};
        for (const auto& [suffix, format] : suffixes)
        {
            if (baseName.endsWith(suffix, Qt::CaseInsensitive))
            {
                baseName.chop(suffix.size());
                options.format = format;
                break;
            }
        }
        options.saveDir = saveDir;
        options.baseName = baseName;
        options.enableCompression = options.format != core::RecordingFormat::Binary;
        return true;
    }

    void ImageWorkspace::saveDocumentAs(const QString& documentId)
    {
        auto* workspace = m_core->imageWorkspace();
        const auto document = workspace->document(documentId);
        if (!document.isValid())
        {
            return;
        }
        scopeone::core::ScopeOneCore::RecordingSaveOptions options;
        if (askSaveOptions(m_viewerHost, document.title, options))
        {
            workspace->saveDocument(document.id, options);
        }
    }

    void ImageWorkspace::connectViewer(PreviewWidget* preview)
    {
        connect(preview, &PreviewWidget::analysisToolChanged, this, [this](PreviewWidget::AnalysisTool tool)
        {
            for (const auto& entry : std::as_const(m_toolStripButtons))
            {
                if (entry.second == static_cast<int>(tool))
                {
                    entry.first->setChecked(true);
                }
            }
        });
        connect(preview, &PreviewWidget::layerClicked,
                this, [this](const QString& layerKey) { setActiveLayerKey(layerKey); });
        connect(preview, &PreviewWidget::mousePositionChanged,
                this, [this](const QPoint& position)
                {
                    emit mousePositionChanged(position);
                });
        auto* scene = preview->sceneModel();
        connect(preview, &PreviewWidget::availableLayerKeysChanged,
                this, [this](const QStringList&) { updateViewerToolbar(); });
        connect(preview, &PreviewWidget::zoomLevelChanged,
                this, [this](int) { updateViewerToolbar(); });
        connect(preview, &PreviewWidget::fitToWindowChanged,
                this, [this](bool) { updateViewerToolbar(); });
        connect(scene, &scopeone::core::ImageSceneModel::layerLayoutChanged,
                this, [this](scopeone::core::ImageSceneModel::LayerLayout) { updateViewerToolbar(); });
        connect(preview, &PreviewWidget::viewDimensionModeChanged,
                this, [this](PreviewWidget::ViewDimensionMode)
                {
                    emit viewDimensionModeChanged();
                    updateViewerToolbar();
                });
        connect(scene, &scopeone::core::ImageSceneModel::layersChanged,
                this, &ImageWorkspace::syncActiveLayer);
        connect(scene, &scopeone::core::ImageSceneModel::markupsChanged,
                this, [this]()
                {
                    if (!m_core->imageWorkspace()->activeDocumentId().isEmpty())
                    {
                        updateLineProfile();
                    }
                });
    }

    void ImageWorkspace::updateLineProfile()
    {
        for (const auto& markup : m_core->imageSceneModel()->markups())
        {
            if (markup.layerKey == activeLayerKey()
                && markup.role == scopeone::core::ImageSceneModel::MarkupRole::CrossSection)
            {
                QVector<int> values;
                if (lineProfile(markup.layerKey, markup.start, markup.end, values))
                {
                    emit lineProfileUpdated(markup.layerKey, values);
                }
                return;
            }
        }
    }
}
