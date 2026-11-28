#pragma once

#include "scopeone/ScopeOneCore.h"

#include <QObject>
#include <QPoint>
#include <QStringList>

class QAction;
class QComboBox;
class QLabel;
class QWidget;
class QToolBar;
class QToolButton;
class QVBoxLayout;

namespace scopeone::core
{
    class ImageSceneModel;
}

namespace scopeone::ui
{
    class PreviewWidget;

    // Asks for a folder and a dataset name, whose suffix (.ome.tiff, .ome.zarr, .tiff or .bin) picks
    // the format. False when the user cancels.
    bool askSaveOptions(QWidget* parent,
                        const QString& defaultName,
                        core::ScopeOneCore::RecordingSaveOptions& options);

    class ImageWorkspace : public QObject
    {
        Q_OBJECT

    public:
        explicit ImageWorkspace(scopeone::core::ScopeOneCore* core,
                                QWidget* windowParent,
                                QObject* parent = nullptr);
        ~ImageWorkspace() override;

        QWidget* viewerHost() const;
        // Moves the selection tools and the view controls into the toolbar of the window
        void moveViewerControlsTo(QToolBar* target);
        void setLiveViewer(PreviewWidget* previewWidget);
        void setVisibleLayers(const QStringList& layerKeys, bool sideBySide = false);
        scopeone::core::ImageSceneModel* activeSceneModel() const;
        PreviewWidget* activePreviewWidget() const;
        scopeone::core::ImageFrame frameForLayer(const QString& layerKey) const;
        bool histogram(const QString& layerKey,
                       scopeone::core::ScopeOneCore::HistogramStats& stats) const;
        void requestHistogram(const QString& layerKey);
        bool autoLayerLevels(const QString& layerKey);
        bool fullLayerLevels(const QString& layerKey);
        bool setLayerAutoStretchEnabled(const QString& layerKey, bool enabled);
        bool layerAutoStretchEnabled(const QString& layerKey) const;
        bool lineProfile(const QString& layerKey,
                         const QPoint& start,
                         const QPoint& end,
                         QVector<int>& values) const;
        bool pixelValue(const QString& layerKey, const QPoint& point, int& value) const;
        double pixelSizeUm(const QString& layerKey) const;
        QString activeLayerKey() const;
        void setActiveLayerKey(const QString& layerKey);
        void saveDocumentAs(const QString& documentId = QString());

    signals:
        void activeViewerChanged();
        void viewDimensionModeChanged();
        void activeLayerChanged(const QString& layerKey);
        void activeFrameChanged();
        void mousePositionChanged(const QPoint& widgetPos);
        void lineProfileUpdated(const QString& layerKey, const QVector<int>& values);

    private:
        void connectViewer(PreviewWidget* previewWidget);
        void setupViewerToolbar();
        void setupToolStrip();
        void updateViewerToolbar();
        void syncActiveLayer();
        void updateLineProfile();

        scopeone::core::ScopeOneCore* m_core{nullptr};
        QWidget* m_viewerHost{nullptr};
        QVBoxLayout* m_viewerLayout{nullptr};
        QToolBar* m_viewerToolbar{nullptr};
        QWidget* m_toolStrip{nullptr};
        QList<QPair<QToolButton*, int>> m_toolStripButtons;
        QAction* m_fitToWindowAction{nullptr};
        QAction* m_oneToOneAction{nullptr};
        QAction* m_dimensionAction{nullptr};
        QAction* m_reset3dAction{nullptr};
        QComboBox* m_layoutCombo{nullptr};
        QAction* m_linkAction{nullptr};
        QComboBox* m_zoomCombo{nullptr};
        PreviewWidget* m_livePreviewWidget{nullptr};
        QString m_liveLayerKey;
    };
}
