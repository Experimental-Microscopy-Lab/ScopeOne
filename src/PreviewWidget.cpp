#include "PreviewWidget.h"
#include "scopeone/ImageOps.h"

#include "scopeone/ImageSceneModel.h"
#include "scopeone/ScopeOneCore.h"
#include <QCursor>
#include <QDebug>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QElapsedTimer>
#include <chrono>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QMimeData>
#include <QPainter>
#include <QSettings>
#include <QPushButton>
#include <QSignalBlocker>
#include <QCheckBox>
#include <QSlider>
#include <QContextMenuEvent>
#include <QMouseEvent>
#include <QPalette>
#include <QKeyEvent>
#include <QLineF>
#include <QMatrix4x4>
#include <QOpenGLContext>
#include <QSurfaceFormat>
#include <QUrl>
#include <QVector3D>
#include <QtGlobal>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <vector>

namespace scopeone::ui
{
    using scopeone::core::ImageFrame;
    using scopeone::core::ScopeOneCore;

    namespace
    {
        // Latency probe: the file named by SCOPEONE_LATENCY_FILE, flushed once a second
        QFile* latencyProbeFile()
        {
            static QFile file(qEnvironmentVariable("SCOPEONE_LATENCY_FILE"));
            static QElapsedTimer sinceFlush;
            if (file.fileName().isEmpty())
                return nullptr;
            if (!file.isOpen())
            {
                file.open(QIODevice::Append | QIODevice::Text);
                sinceFlush.start();
            }
            if (sinceFlush.elapsed() >= 1000)
            {
                file.flush();
                sinceFlush.restart();
            }
            return &file;
        }

        qint64 latencyProbeNowNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
        }

        constexpr int kColormapSize = 256;

        QByteArray loadImageJLut(const QString& name)
        {
            QFile file(QStringLiteral(":/luts/%1.lut").arg(name));
            if (!file.open(QIODevice::ReadOnly))
            {
                return {};
            }

            const QByteArray planar = file.readAll();
            if (planar.size() != kColormapSize * 3)
            {
                return {};
            }

            QByteArray interleaved;
            interleaved.reserve(planar.size());
            for (int index = 0; index < kColormapSize; ++index)
            {
                interleaved.append(planar[index]);
                interleaved.append(planar[kColormapSize + index]);
                interleaved.append(planar[2 * kColormapSize + index]);
            }
            return interleaved;
        }

        QByteArray buildColormapAtlas(const QStringList& names)
        {
            QByteArray atlas;
            atlas.reserve(names.size() * kColormapSize * 3);
            for (const QString& name : names)
            {
                const QByteArray data = loadImageJLut(name);
                if (data.size() != kColormapSize * 3)
                {
                    qCritical() << "PreviewWidget: failed to load colormap" << name;
                    return {};
                }
                atlas.append(data);
            }
            return atlas;
        }

        int colormapIndex(const QString& name)
        {
            const QStringList names = ImageSceneModel::supportedColormaps();
            for (int index = 0; index < names.size(); ++index)
            {
                if (names[index].compare(name, Qt::CaseInsensitive) == 0)
                {
                    return index;
                }
            }
            return 0;
        }

        // Builds a stable layer key for raw or processed preview
        QString previewLayerKey(const QString& cameraId, bool processed)
        {
            return processed
                       ? ScopeOneCore::processedLayerKey(cameraId)
                       : ScopeOneCore::rawLayerKey(cameraId);
        }

        // Normalizes one source id before it becomes a layer key
        QString normalizedSourceId(const QString& sourceId)
        {
            return sourceId.trimmed();
        }

        // Normalize source ids before they become layer keys
        QStringList normalizedSourceIds(const QStringList& sourceIds)
        {
            QStringList normalizedIds;
            normalizedIds.reserve(sourceIds.size());
            for (const QString& sourceId : sourceIds)
            {
                const QString trimmedSourceId = normalizedSourceId(sourceId);
                if (!trimmedSourceId.isEmpty() && !normalizedIds.contains(trimmedSourceId))
                {
                    normalizedIds.append(trimmedSourceId);
                }
            }
            return normalizedIds;
        }

        // Builds all valid layer keys for available cameras
        QSet<QString> validPreviewLayerKeys(const QStringList& cameraIds)
        {
            QSet<QString> keys;
            for (const QString& cameraId : normalizedSourceIds(cameraIds))
            {
                keys.insert(previewLayerKey(cameraId, false));
                keys.insert(previewLayerKey(cameraId, true));
            }
            return keys;
        }

        // Clips one line to a rectangle
        bool clipLineToRect(const QPoint& start,
                            const QPoint& end,
                            const QRect& rect,
                            QPoint& clippedStart,
                            QPoint& clippedEnd)
        {
            if (rect.isEmpty())
            {
                return false;
            }

            const double left = rect.left();
            const double right = rect.right();
            const double top = rect.top();
            const double bottom = rect.bottom();
            const double x0 = start.x();
            const double y0 = start.y();
            const double dx = end.x() - start.x();
            const double dy = end.y() - start.y();
            double u1 = 0.0;
            double u2 = 1.0;

            const auto clipBoundary = [&u1, &u2](double p, double q)
            {
                if (qFuzzyIsNull(p))
                {
                    return q >= 0.0;
                }
                const double r = q / p;
                if (p < 0.0)
                {
                    if (r > u2)
                    {
                        return false;
                    }
                    if (r > u1)
                    {
                        u1 = r;
                    }
                    return true;
                }
                if (r < u1)
                {
                    return false;
                }
                if (r < u2)
                {
                    u2 = r;
                }
                return true;
            };

            if (!clipBoundary(-dx, x0 - left)
                || !clipBoundary(dx, right - x0)
                || !clipBoundary(-dy, y0 - top)
                || !clipBoundary(dy, bottom - y0)
                || u1 > u2)
            {
                return false;
            }

            clippedStart = QPoint(qBound(rect.left(), qRound(x0 + u1 * dx), rect.right()),
                                  qBound(rect.top(), qRound(y0 + u1 * dy), rect.bottom()));
            clippedEnd = QPoint(qBound(rect.left(), qRound(x0 + u2 * dx), rect.right()),
                                qBound(rect.top(), qRound(y0 + u2 * dy), rect.bottom()));
            return clippedStart != clippedEnd;
        }

        double pointSegmentDistance(const QPoint& point, const QPoint& start, const QPoint& end)
        {
            const double dx = end.x() - start.x();
            const double dy = end.y() - start.y();
            if (qFuzzyIsNull(dx) && qFuzzyIsNull(dy))
            {
                return QLineF(QPointF(point), QPointF(start)).length();
            }

            const double t = qBound(0.0,
                                    ((point.x() - start.x()) * dx + (point.y() - start.y()) * dy)
                                        / (dx * dx + dy * dy),
                                    1.0);
            const QPointF projected(start.x() + t * dx, start.y() + t * dy);
            return QLineF(QPointF(point), projected).length();
        }
    } // namespace

    // Creates the OpenGL preview widget
    PreviewWidget::PreviewWidget(ImageSceneModel* sceneModel, QWidget* parent)
        : QOpenGLWidget(parent),
          m_sceneModel(sceneModel)
    {
        connect(m_sceneModel, &ImageSceneModel::layersChanged,
                this, [this]()
                {
                    emit availableLayerKeysChanged(availableLayerKeys());
                    emit visibleLayerKeysChanged(visibleLayerKeys());
                    updateLayerInfoDisplay();
                    updateImageDisplay();
                });
        connect(m_sceneModel, &ImageSceneModel::layerDisplayChanged,
                this, [this](const QString&)
                {
                    emit visibleLayerKeysChanged(visibleLayerKeys());
                    updateImageDisplay();
                });
        connect(m_sceneModel, &ImageSceneModel::sourceDisplayTransformChanged,
                this, [this](const QString&)
                {
                    update();
                });
        connect(m_sceneModel, &ImageSceneModel::markupsChanged,
                this, [this]()
                {
                    update();
                });

        m_drawnFpsTimer.setInterval(1000);
        connect(&m_drawnFpsTimer, &QTimer::timeout, this, [this]()
        {
            const double seconds = static_cast<double>(m_drawnFpsClock.restart()) / 1000.0;
            QMap<QString, double> rates;
            for (auto it = m_drawnCounts.cbegin(); it != m_drawnCounts.cend(); ++it)
            {
                rates.insert(it.key(), seconds > 0.0 ? it.value() / seconds : 0.0);
            }
            m_drawnCounts.clear();
            if (rates != m_layerDrawnFps)
            {
                m_layerDrawnFps = rates;
                updateLayerInfoDisplay();
            }
        });
        m_drawnFpsClock.start();
        m_drawnFpsTimer.start();

        setMinimumSize(256, 256);
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setAcceptDrops(true);

        m_placeholderLabel = new QLabel(m_placeholderText, this);
        m_placeholderLabel->setAlignment(Qt::AlignCenter);
        m_placeholderLabel->setWordWrap(true);
        m_placeholderLabel->setTextFormat(Qt::PlainText);
        m_placeholderLabel->setForegroundRole(QPalette::PlaceholderText);
        m_placeholderLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
        QFont placeholderFont = font();
        if (placeholderFont.pointSizeF() > 0.0)
        {
            placeholderFont.setPointSizeF(placeholderFont.pointSizeF() + 1.0);
        }
        m_placeholderLabel->setFont(placeholderFont);
        m_placeholderLabel->setGeometry(rect());

        m_sliceBar = new QWidget(this);
        m_sliceBar->setStyleSheet(QStringLiteral(
            "QWidget { background: rgba(20, 24, 28, 220); border-radius: 5px; }"
            "QLabel { color: white; }"
            "QPushButton { color: white; padding: 2px 6px; }"));
        // One row for each axis, one above the other as in Fiji, and the play button beside them
        auto* sliceLayout = new QHBoxLayout(m_sliceBar);
        sliceLayout->setContentsMargins(6, 2, 6, 2);
        sliceLayout->setSpacing(4);
        auto* rowsLayout = new QVBoxLayout;
        rowsLayout->setSpacing(1);
        m_sliceLabel = new QLabel(m_sliceBar);
        m_sliceSlider = new QSlider(Qt::Horizontal, m_sliceBar);
        m_sliceSlider->setMinimumWidth(30);
        m_slicePlayButton = new QPushButton(QStringLiteral("Play"), m_sliceBar);
        m_slicePlayButton->setCheckable(true);
        auto* singleRow = new QHBoxLayout;
        singleRow->addWidget(m_sliceLabel);
        singleRow->addWidget(m_sliceSlider, 1);
        rowsLayout->addLayout(singleRow);
        const int axisLabelWidth = fontMetrics().horizontalAdvance(QStringLiteral("C 9999/9999")) + 4;
        for (int axis = 0; axis < 3; ++axis)
        {
            m_axisLabels[axis] = new QLabel(m_sliceBar);
            m_axisLabels[axis]->setMinimumWidth(axisLabelWidth);
            m_axisSliders[axis] = new QSlider(Qt::Horizontal, m_sliceBar);
            m_axisSliders[axis]->setMinimumWidth(30);
            m_axisLabels[axis]->hide();
            m_axisSliders[axis]->hide();
            auto* axisRow = new QHBoxLayout;
            axisRow->addWidget(m_axisLabels[axis]);
            axisRow->addWidget(m_axisSliders[axis], 1);
            rowsLayout->addLayout(axisRow);
            connect(m_axisSliders[axis], &QSlider::valueChanged, this, [this](int) { onAxisSliderChanged(); });
        }
        sliceLayout->addLayout(rowsLayout, 1);
        auto* sideLayout = new QVBoxLayout;
        sideLayout->setSpacing(1);
        sideLayout->addWidget(m_slicePlayButton);
        m_compositeCheck = new QCheckBox(tr("Composite"), m_sliceBar);
        m_compositeCheck->setStyleSheet(QStringLiteral("QCheckBox { color: white; }"));
        m_compositeCheck->hide();
        connect(m_compositeCheck, &QCheckBox::toggled, this, [this](bool enabled)
        {
            m_layerComposite.insert(m_activeLayerKey, enabled);
            emit layerCompositeRequested(m_activeLayerKey, enabled);
        });
        sideLayout->addWidget(m_compositeCheck);
        sliceLayout->addLayout(sideLayout);
        connect(m_sliceSlider, &QSlider::valueChanged,
                this, [this](int index)
                {
                    m_layerSliceIndices[m_activeLayerKey] = index;
                    m_sliceLabel->setText(sliceLabelText(index + 1, m_sliceBar->width() < 260));
                    emit layerSliceIndexRequested(m_activeLayerKey, index);
                    followActiveSlice();
                });
        connect(m_slicePlayButton, &QPushButton::toggled,
                this, [this](bool enabled)
                {
                    m_slicePlayButton->setText(enabled ? QStringLiteral("Stop")
                                                       : QStringLiteral("Play"));
                    if (enabled)
                    {
                        m_sliceTimer.start();
                    }
                    else
                    {
                        m_sliceTimer.stop();
                    }
                });
        m_sliceTimer.setInterval(120);
        connect(&m_sliceTimer, &QTimer::timeout,
                this, [this]()
                {
                    scopeone::core::StackShape shape;
                    if (activeStackShape(shape) && shape.isHyperstack())
                    {
                        // The slider of time, or of Z when there is no time, goes round
                        const int axis = shape.frames > 1 ? 2 : (shape.slices > 1 ? 1 : 0);
                        m_axisSliders[axis]->setValue(
                            (m_axisSliders[axis]->value() + 1) % (m_axisSliders[axis]->maximum() + 1));
                        return;
                    }
                    m_sliceSlider->setValue(
                        (m_sliceSlider->value() + 1) % (m_sliceSlider->maximum() + 1));
                });
        m_sliceBar->hide();

    }

    // Releases cached OpenGL textures
    PreviewWidget::~PreviewWidget()
    {
        cleanupTextureCache();
    }

    // Stores one frame in the preview sink cache and reports whether it replaced one
    bool PreviewWidget::storeSourceFrame(const QString& sourceId,
                                         FrameRole role,
                                         const ImageFrame& frame)
    {
        QMutexLocker lock(&m_mutex);
        FrameSourceState& frameState = m_frameSources[sourceId];
        ++m_nextFrameRevision;
        bool hadFrame = false;
        if (role == FrameRole::Processed)
        {
            hadFrame = frameState.processedFrame.isValid();
            frameState.processedFrame = frame;
            frameState.processedRevision = m_nextFrameRevision;
        }
        else
        {
            hadFrame = frameState.rawFrame.isValid();
            frameState.rawFrame = frame;
            frameState.rawRevision = m_nextFrameRevision;
        }
        return hadFrame;
    }

    // Initializes display statistics for one layer
    void PreviewWidget::initializeLayerInfo(const QString& layerKey)
    {
        if (!m_layerFps.contains(layerKey))
        {
            m_layerFps.insert(layerKey, 0.0);
            updateLayerInfoDisplay();
        }
    }

    // Stores one graph processed frame and updates layer statistics
    void PreviewWidget::setGraphProcessedFrame(const ImageFrame& frame)
    {
        const QString sourceId = normalizedSourceId(frame.cameraId);
        if (sourceId.isEmpty() || !frame.isValid())
        {
            return;
        }
        const bool hadProcessedFrame = storeSourceFrame(sourceId, FrameRole::Processed, frame);
        initializeLayerInfo(previewLayerKey(sourceId, true));

        const bool registeredCamera = registerAvailableCamera(sourceId);
        if (!hadProcessedFrame)
        {
            emit availableLayerKeysChanged(availableLayerKeys());
        }

        if (registeredCamera)
        {
            return;
        }
        updateImageDisplay();
    }

    // Stores one graph raw frame and updates layer statistics
    void PreviewWidget::setGraphRawFrame(const ImageFrame& frame)
    {
        const QString sourceId = normalizedSourceId(frame.cameraId);
        if (sourceId.isEmpty() || !frame.isValid())
        {
            return;
        }
        storeSourceFrame(sourceId, FrameRole::Raw, frame);
        initializeLayerInfo(previewLayerKey(sourceId, false));
        if (registerAvailableCamera(sourceId))
        {
            return;
        }
        update();
    }

    // Clears live throughput windows when preview stops
    void PreviewWidget::resetLiveFrameRates()
    {
        for (auto it = m_layerFps.begin(); it != m_layerFps.end(); ++it)
        {
            if (ScopeOneCore::isRawLayerKey(it.key()) || ScopeOneCore::isProcessedLayerKey(it.key()))
            {
                it.value() = 0.0;
            }
        }
        updateLayerInfoDisplay();
    }

    void PreviewWidget::setLayerFrameRates(const QMap<QString, double>& frameRates)
    {
        // Latency probe: the frames that reached each layer, per second
        if (QFile* const file = latencyProbeFile())
        {
            const qint64 nowMs = latencyProbeNowNs() / 1000000;
            for (auto it = frameRates.cbegin(); it != frameRates.cend(); ++it)
            {
                file->write(QStringLiteral("rate %1 %2 %3\n").arg(nowMs).arg(it.key()).arg(it.value(), 0, 'f', 2).toUtf8());
            }
        }
        m_layerFps = frameRates;
        updateLayerInfoDisplay();
    }

    // Changes how multiple preview layers are laid out
    void PreviewWidget::setLayerLayoutMode(LayerLayoutMode mode)
    {
        if (m_layerLayoutMode == mode)
        {
            return;
        }
        m_layerLayoutMode = mode;
        updateSliceBar();
        updateImageDisplay();
        emit layerLayoutModeChanged(m_layerLayoutMode);
    }

    PreviewWidget::LayerLayoutMode PreviewWidget::layerLayoutMode() const
    {
        return m_layerLayoutMode;
    }

    void PreviewWidget::setViewLinked(bool linked)
    {
        if (m_viewLinked == linked)
        {
            return;
        }
        // The active tile keeps its view: linking starts all tiles from it, unlinking leaves each
        // tile where the linked view was
        const QString controlKey = viewportControlLayerKey();
        if (linked)
        {
            m_linkedViewportState = m_viewportStates.value(controlKey);
        }
        else
        {
            for (const QString& key : visibleLayerKeys())
            {
                m_viewportStates[key] = m_linkedViewportState;
            }
        }
        m_viewLinked = linked;
        followActiveSlice();
        update();
    }

    // Replaces the available camera list and keeps valid visible layers
    void PreviewWidget::setAvailableCameraIds(const QStringList& cameraIds)
    {
        m_availableCameraIds = normalizedSourceIds(cameraIds);
        emit availableCameraIdsChanged(m_availableCameraIds);
        emit visibleLayerKeysChanged(visibleLayerKeys());
        emit availableLayerKeysChanged(availableLayerKeys());
        updateImageDisplay();
    }

    // Adds a graph static image frame as a preview layer
    QString PreviewWidget::setGraphStaticLayerFrame(const QString& layerId,
                                                    const ImageFrame& frame)
    {
        const QString normalizedId = layerId.trimmed();
        if (normalizedId.isEmpty() || !frame.isValid())
        {
            return {};
        }

        const QString layerKey = ScopeOneCore::staticLayerKey(normalizedId);
        const QString sourceId = ScopeOneCore::sourceIdFromLayerKey(layerKey);
        if (normalizedSourceId(frame.cameraId) != sourceId)
        {
            return {};
        }
        const bool hadStaticLayer = m_staticSourceIds.contains(sourceId);
        m_staticSourceIds.insert(sourceId);

        storeSourceFrame(sourceId, FrameRole::Raw, frame);
        initializeLayerInfo(layerKey);

        updateLayerInfoDisplay();
        if (!hadStaticLayer)
        {
            emit availableLayerKeysChanged(availableLayerKeys());
            emit visibleLayerKeysChanged(visibleLayerKeys());
        }
        updateImageDisplay();
        return layerKey;
    }

    // Moves one slice along an axis, or along the only one the image has; it stops at the ends
    void PreviewWidget::stepSlice(QChar axis, int delta)
    {
        scopeone::core::StackShape shape;
        if (activeStackShape(shape) && shape.isHyperstack())
        {
            const int index = axis == QLatin1Char('C') ? 0 : (axis == QLatin1Char('Z') ? 1 : 2);
            QSlider* slider = m_axisSliders[index];
            if (slider->isVisible())
            {
                slider->setValue(std::clamp(slider->value() + delta, slider->minimum(), slider->maximum()));
            }
            return;
        }
        if (m_sliceSlider->isVisible())
        {
            m_sliceSlider->setValue(std::clamp(m_sliceSlider->value() + delta, m_sliceSlider->minimum(),
                                               m_sliceSlider->maximum()));
        }
    }

    // "Z 3 / 12" for an image that has only the Z axis, and likewise for time or channels, else "Slice 3 / 12"
    QString PreviewWidget::sliceLabelText(int current, bool compact) const
    {
        const int sliceCount = m_layerSliceCounts.value(m_activeLayerKey, 1);
        if (compact)
        {
            return tr("%1/%2").arg(current).arg(sliceCount);
        }
        QString name = tr("Slice");
        scopeone::core::StackShape shape;
        if (activeStackShape(shape) && shape.axisCount() == 1)
        {
            name = shape.slices > 1 ? QStringLiteral("Z") : (shape.frames > 1 ? QStringLiteral("T") : QStringLiteral("C"));
        }
        return tr("%1 %2 / %3").arg(name).arg(current).arg(sliceCount);
    }

    void PreviewWidget::setLayerComposite(const QString& layerKey, bool composite)
    {
        m_layerComposite.insert(layerKey, composite);
        updateSliceBar();
    }

    void PreviewWidget::setLayerStackShape(const QString& layerKey, const scopeone::core::StackShape& shape)
    {
        m_layerStackShapes.insert(layerKey, shape);
        updateSliceBar();
    }

    // The shape of the active layer, when it has one that fits the slices
    bool PreviewWidget::activeStackShape(scopeone::core::StackShape& shape) const
    {
        const auto found = m_layerStackShapes.constFind(m_activeLayerKey);
        if (found == m_layerStackShapes.constEnd())
        {
            return false;
        }
        shape = found.value();
        return shape.channels * shape.slices * shape.frames == m_layerSliceCounts.value(m_activeLayerKey, 1);
    }

    // Picks the slice that the positions on the axis sliders stand for
    void PreviewWidget::onAxisSliderChanged()
    {
        scopeone::core::StackShape shape;
        if (!activeStackShape(shape))
        {
            return;
        }
        // The axis sliders are in the order channel, Z, time
        const bool composite = m_layerComposite.value(m_activeLayerKey, false) && shape.channels > 1;
        const auto value = [this, composite](QChar letter)
        {
            if (composite && letter == QLatin1Char('C'))
            {
                return 0;
            }
            const int axis = letter == QLatin1Char('C') ? 0 : (letter == QLatin1Char('Z') ? 1 : 2);
            return m_axisSliders[axis]->value();
        };
        int index = 0;
        for (const QChar letter : shape.order)
        {
            index = index * shape.axisSize(letter) + value(letter);
        }
        for (int axis = 0; axis < 3; ++axis)
        {
            const QChar letter = QLatin1Char(axis == 0 ? 'C' : (axis == 1 ? 'Z' : 'T'));
            m_axisLabels[axis]->setText(tr("%1 %2/%3").arg(letter).arg(m_axisSliders[axis]->value() + 1)
                                            .arg(shape.axisSize(letter)));
        }
        m_layerSliceIndices[m_activeLayerKey] = index;
        emit layerSliceIndexRequested(m_activeLayerKey, index);
        followActiveSlice();
    }

    // The sizes of the axes C, Z and T of a layer and their order from the slowest to the fastest.
    // A layer whose shape is not known is taken as a series in time.
    QString PreviewWidget::sliceAxes(const QString& layerKey, int sizes[3]) const
    {
        const int sliceCount = m_layerSliceCounts.value(layerKey, 1);
        const auto found = m_layerStackShapes.constFind(layerKey);
        if (found != m_layerStackShapes.constEnd()
            && found->channels * found->slices * found->frames == sliceCount)
        {
            sizes[0] = found->channels;
            sizes[1] = found->slices;
            sizes[2] = found->frames;
            return found->order;
        }
        sizes[0] = 1;
        sizes[1] = 1;
        sizes[2] = sliceCount;
        return QStringLiteral("T");
    }

    // With linked tiles, the other stacks go to the channel, Z and time of the active layer on
    // each axis that both have
    void PreviewWidget::followActiveSlice()
    {
        if (!m_viewLinked || m_layerLayoutMode != LayerLayoutMode::SideBySide)
        {
            return;
        }
        const auto axisOf = [](QChar letter)
        {
            return letter == QLatin1Char('C') ? 0 : (letter == QLatin1Char('Z') ? 1 : 2);
        };
        const auto split = [&axisOf](const QString& order, const int sizes[3], int index, int position[3])
        {
            for (int i = order.size() - 1; i >= 0; --i)
            {
                const int axis = axisOf(order.at(i));
                position[axis] = index % sizes[axis];
                index /= sizes[axis];
            }
        };

        int sizes[3];
        const QString order = sliceAxes(m_activeLayerKey, sizes);
        int position[3]{0, 0, 0};
        split(order, sizes, m_layerSliceIndices.value(m_activeLayerKey), position);
        for (const QString& key : visibleLayerKeys())
        {
            if (key == m_activeLayerKey || m_layerSliceCounts.value(key, 1) <= 1)
            {
                continue;
            }
            int targetSizes[3];
            const QString targetOrder = sliceAxes(key, targetSizes);
            int target[3]{0, 0, 0};
            split(targetOrder, targetSizes, m_layerSliceIndices.value(key), target);
            for (int axis = 0; axis < 3; ++axis)
            {
                if (sizes[axis] > 1 && targetSizes[axis] > 1)
                {
                    target[axis] = std::min(position[axis], targetSizes[axis] - 1);
                }
            }
            int index = 0;
            for (const QChar letter : targetOrder)
            {
                const int axis = axisOf(letter);
                index = index * targetSizes[axis] + target[axis];
            }
            if (index != m_layerSliceIndices.value(key))
            {
                m_layerSliceIndices[key] = index;
                emit layerSliceIndexRequested(key, index);
            }
        }
    }

    void PreviewWidget::setLayerSliceCount(const QString& layerKey, int sliceCount)
    {
        const int normalizedSliceCount = qMax(1, sliceCount);
        m_layerSliceCounts.insert(layerKey, normalizedSliceCount);
        m_layerSliceIndices.insert(layerKey,
                                   qBound(0,
                                          m_layerSliceIndices.value(layerKey),
                                          normalizedSliceCount - 1));
        updateSliceBar();
    }

    // Adds or updates one realtime tool layer
    QString PreviewWidget::setGraphToolLayerFrame(const QString& layerId,
                                                   const ImageFrame& frame)
    {
        const QString normalizedId = layerId.trimmed();
        if (normalizedId.isEmpty() || !frame.isValid())
        {
            return {};
        }
        const QString layerKey = ScopeOneCore::toolLayerKey(normalizedId);
        const QString sourceId = ScopeOneCore::sourceIdFromLayerKey(layerKey);
        if (normalizedSourceId(frame.cameraId) != sourceId)
        {
            return {};
        }
        const bool newLayer = !m_toolSourceIds.contains(sourceId);
        m_toolSourceIds.insert(sourceId);
        storeSourceFrame(sourceId, FrameRole::Raw, frame);
        initializeLayerInfo(layerKey);
        updateLayerInfoDisplay();
        updateImageDisplay();
        if (newLayer)
        {
            emit availableLayerKeysChanged(availableLayerKeys());
            emit visibleLayerKeysChanged(visibleLayerKeys());
        }
        return layerKey;
    }

    // Removes one static image layer from the preview
    bool PreviewWidget::removeStaticLayer(const QString& layerKey)
    {
        const QString sourceId = ScopeOneCore::sourceIdFromLayerKey(layerKey);
        if (layerKey != ScopeOneCore::staticLayerKey(sourceId) || !m_staticSourceIds.contains(sourceId))
        {
            return false;
        }

        removeStaticLayerData(sourceId);
        updateLayerInfoDisplay();
        emit visibleLayerKeysChanged(visibleLayerKeys());
        emit availableLayerKeysChanged(availableLayerKeys());
        updateSliceBar();
        updateImageDisplay();
        return true;
    }

    // Removes all static image layers from the preview
    void PreviewWidget::clearStaticLayers()
    {
        if (m_staticSourceIds.isEmpty())
        {
            return;
        }

        QStringList sourceIds;
        sourceIds.reserve(m_staticSourceIds.size());
        for (const QString& sourceId : m_staticSourceIds)
        {
            sourceIds.append(sourceId);
        }
        for (const QString& sourceId : sourceIds)
        {
            removeStaticLayerData(sourceId);
        }

        updateLayerInfoDisplay();
        emit visibleLayerKeysChanged(visibleLayerKeys());
        emit availableLayerKeysChanged(availableLayerKeys());
        updateSliceBar();
        updateImageDisplay();
    }

    QStringList PreviewWidget::availableCameraIds() const
    {
        return m_availableCameraIds;
    }

    QStringList PreviewWidget::availableLayerKeys() const
    {
        QStringList availableKeys;
        QSet<QString> availableSet;

        QMap<QString, FrameSourceState> frameSources = snapshotFrameSources();
        for (const QString& cameraId : m_availableCameraIds)
        {
            const QString rawKey = previewLayerKey(cameraId, false);
            availableKeys.append(rawKey);
            availableSet.insert(rawKey);

            const auto it = frameSources.constFind(cameraId);
            if (it != frameSources.constEnd() && it.value().processedFrame.isValid())
            {
                const QString processedKey = previewLayerKey(cameraId, true);
                availableKeys.append(processedKey);
                availableSet.insert(processedKey);
            }
        }
        for (const QString& sourceId : m_staticSourceIds)
        {
            const QString layerKey = ScopeOneCore::staticLayerKey(sourceId);
            scopeone::core::DocumentLayer layer;
            if (!m_sceneModel->findLayer(layerKey, layer))
            {
                continue;
            }
            availableKeys.append(layerKey);
            availableSet.insert(layerKey);
        }
        for (const QString& sourceId : m_toolSourceIds)
        {
            const QString layerKey = ScopeOneCore::toolLayerKey(sourceId);
            scopeone::core::DocumentLayer layer;
            if (!m_sceneModel->findLayer(layerKey, layer))
            {
                continue;
            }
            availableKeys.append(layerKey);
            availableSet.insert(layerKey);
        }

        QStringList layerKeys;
        layerKeys.reserve(availableKeys.size());
        for (const QString& layerKey : m_sceneModel->layerIds())
        {
            if (availableSet.contains(layerKey))
            {
                layerKeys.append(layerKey);
            }
        }
        for (const QString& layerKey : availableKeys)
        {
            if (!layerKeys.contains(layerKey))
            {
                layerKeys.append(layerKey);
            }
        }
        return layerKeys;
    }

    QStringList PreviewWidget::visibleLayerKeys() const
    {
        QStringList visibleLayers;
        const QSet<QString> validKeys = validLayerKeys();
        for (const QString& layerKey : m_sceneModel->layerIds())
        {
            scopeone::core::DocumentLayer layer;
            if (validKeys.contains(layerKey)
                && m_sceneModel->findLayer(layerKey, layer)
                && layer.display.visible)
            {
                visibleLayers.append(layerKey);
            }
        }
        return visibleLayers;
    }

    QStringList PreviewWidget::supportedLayerColormaps() const
    {
        return ImageSceneModel::supportedColormaps();
    }

    QStringList PreviewWidget::supportedLayerBlendingModes() const
    {
        return ImageSceneModel::supportedBlendingModes();
    }

    QString PreviewWidget::layerName(const QString& layerKey) const
    {
        scopeone::core::DocumentLayer layer;
        if (m_sceneModel->findLayer(layerKey, layer) && !layer.name.isEmpty())
        {
            return layer.name;
        }

        const QString cameraId = ScopeOneCore::sourceIdFromLayerKey(layerKey);
        return ScopeOneCore::isProcessedLayerKey(layerKey)
                   ? QStringLiteral("%1 Processed").arg(cameraId)
                   : QStringLiteral("%1 Raw").arg(cameraId);
    }

    QString PreviewWidget::layerInfoText(const QString& layerKey) const
    {
        if (!m_layerFps.contains(layerKey))
        {
            return {};
        }

        scopeone::core::DocumentLayer layer;
        if (!m_sceneModel->findLayer(layerKey, layer) || layer.width <= 0 || layer.height <= 0)
        {
            return {};
        }

        const QString sourceId = ScopeOneCore::sourceIdFromLayerKey(layerKey);
        if (m_staticSourceIds.contains(sourceId))
        {
            return QStringLiteral("%1x%2")
                .arg(layer.width)
                .arg(layer.height);
        }

        return QStringLiteral("%1x%2 @ %3 FPS, %4 shown")
            .arg(layer.width)
            .arg(layer.height)
            .arg(m_layerFps.value(layerKey), 0, 'f', 1)
            .arg(m_layerDrawnFps.value(layerKey), 0, 'f', 1);
    }

    // Clears preview state for one source
    void PreviewWidget::clearSourceFrames(const QString& sourceId)
    {
        const QString normalizedId = normalizedSourceId(sourceId);
        m_layerFps.remove(previewLayerKey(normalizedId, false));
        m_layerFps.remove(previewLayerKey(normalizedId, true));
        updateLayerInfoDisplay();

        QMutexLocker lock(&m_mutex);
        if (m_frameSources.contains(normalizedId))
        {
            m_frameSources.remove(normalizedId);
            update();
        }
        lock.unlock();

        makeCurrent();
        releaseLayerTexture(previewLayerKey(normalizedId, false));
        releaseLayerTexture(previewLayerKey(normalizedId, true));
        doneCurrent();
        emit availableLayerKeysChanged(availableLayerKeys());
    }

    // Clears all processed preview frame caches
    void PreviewWidget::clearProcessedFrames()
    {
        for (const QString& cameraId : m_availableCameraIds)
        {
            m_layerFps.remove(previewLayerKey(cameraId, true));
        }
        updateLayerInfoDisplay();

        {
            QMutexLocker lock(&m_mutex);
            for (auto it = m_frameSources.begin(); it != m_frameSources.end(); ++it)
            {
                it->processedFrame = ImageFrame();
                it->processedRevision = 0;
            }
        }

        makeCurrent();
        for (const QString& cameraId : m_availableCameraIds)
        {
            releaseLayerTexture(previewLayerKey(cameraId, true));
        }
        doneCurrent();

        emit availableLayerKeysChanged(availableLayerKeys());
        updateImageDisplay();
    }

    // Registers a camera when its first frame arrives
    bool PreviewWidget::registerAvailableCamera(const QString& cameraId)
    {
        const QString sourceId = normalizedSourceId(cameraId);
        if (sourceId.isEmpty() || m_availableCameraIds.contains(sourceId))
        {
            return false;
        }

        m_availableCameraIds.append(sourceId);
        setAvailableCameraIds(m_availableCameraIds);
        return true;
    }

    // Builds default display settings for a raw or processed layer
    PreviewWidget::LayerDisplaySettings PreviewWidget::defaultLayerDisplaySettings(bool processed) const
    {
        LayerDisplaySettings settings;
        settings.visible = false;
        settings.opacityPercent = 100;
        settings.gamma = 1.0;
        settings.colormapIndex = colormapIndex(processed ? QStringLiteral("Green")
                                                         : QStringLiteral("Gray"));
        settings.blending = Blending::Translucent;
        settings.levelMin = 0;
        settings.levelMax = 255;
        settings.levelDomainMax = 255;
        return settings;
    }

    // Returns display settings for one layer id
    PreviewWidget::LayerDisplaySettings PreviewWidget::layerDisplaySettings(const QString& layerKey) const
    {
        scopeone::core::DocumentLayer layer;
        if (m_sceneModel->findLayer(layerKey, layer))
        {
            LayerDisplaySettings settings;
            settings.visible = layer.display.visible;
            settings.opacityPercent = layer.display.opacityPercent;
            settings.gamma = layer.display.gamma;
            settings.colormapIndex = colormapIndex(layer.display.colormap);
            settings.blending = blendingFromName(layer.display.blending);
            settings.levelMin = layer.display.levelMin;
            settings.levelMax = layer.display.levelMax;
            settings.levelDomainMax = layer.display.levelDomainMax;
            return settings;
        }
        return defaultLayerDisplaySettings(ScopeOneCore::isProcessedLayerKey(layerKey));
    }

    PreviewWidget::Blending PreviewWidget::blendingFromName(const QString& name) const
    {
        const QString normalized = name.trimmed().toLower().replace(QStringLiteral("_"), QStringLiteral(" "));
        if (normalized == QStringLiteral("additive")) return Blending::Additive;
        if (normalized == QStringLiteral("minimum")) return Blending::Minimum;
        if (normalized == QStringLiteral("opaque")) return Blending::Opaque;
        if (normalized == QStringLiteral("multiplicative")) return Blending::Multiplicative;
        return Blending::Translucent;
    }

    // Removes stored state for one static image source
    void PreviewWidget::removeStaticLayerData(const QString& sourceId)
    {
        const QString layerKey = ScopeOneCore::staticLayerKey(sourceId);
        m_staticSourceIds.remove(sourceId);
        m_layerSliceCounts.remove(layerKey);
        m_layerSliceIndices.remove(layerKey);
        m_layerFps.remove(layerKey);

        {
            QMutexLocker lock(&m_mutex);
            m_frameSources.remove(sourceId);
        }

        makeCurrent();
        releaseLayerTexture(layerKey);
        doneCurrent();
    }

    // Deletes the texture of one layer. The GL context must be current.
    void PreviewWidget::releaseLayerTexture(const QString& layerKey)
    {
        const auto it = m_textureCache.find(layerKey);
        if (it != m_textureCache.end())
        {
            glDeleteTextures(1, &it.value().texId);
            m_textureCache.erase(it);
        }
    }

    QSet<QString> PreviewWidget::validLayerKeys() const
    {
        QSet<QString> keys = validPreviewLayerKeys(m_availableCameraIds);
        for (const QString& sourceId : m_staticSourceIds)
        {
            keys.insert(ScopeOneCore::staticLayerKey(sourceId));
        }
        for (const QString& sourceId : m_toolSourceIds)
        {
            keys.insert(ScopeOneCore::toolLayerKey(sourceId));
        }
        return keys;
    }

    // Returns the viewport state used by one layer or by the overlay
    PreviewWidget::ViewportState& PreviewWidget::viewportStateForLayer(const QString& layerKey)
    {
        if (m_layerLayoutMode == LayerLayoutMode::Overlay)
        {
            return m_overlayViewportState;
        }
        if (m_viewLinked)
        {
            return m_linkedViewportState;
        }
        return m_viewportStates[layerKey];
    }

    PreviewWidget::ViewportState PreviewWidget::viewportStateForLayer(const QString& layerKey) const
    {
        if (m_layerLayoutMode == LayerLayoutMode::Overlay)
        {
            return m_overlayViewportState;
        }
        if (m_viewLinked)
        {
            return m_linkedViewportState;
        }
        return m_viewportStates.value(layerKey);
    }

    QString PreviewWidget::viewportControlLayerKey() const
    {
        if (!m_activeLayerKey.isEmpty())
        {
            return m_activeLayerKey;
        }
        return visibleLayerKeys().value(0);
    }

    // Sets the preview zoom for the active layer or the overlay
    void PreviewWidget::setZoomPercent(int percent)
    {
        const int nextPercent = qBound(10, percent, 800);
        ViewportState& state = viewportStateForLayer(viewportControlLayerKey());
        if (state.zoomPercent == nextPercent)
        {
            return;
        }
        state.zoomPercent = nextPercent;
        emit zoomLevelChanged(state.zoomPercent);
        update();
    }

    int PreviewWidget::zoomPercent() const
    {
        return viewportStateForLayer(viewportControlLayerKey()).zoomPercent;
    }

    // Enables or disables fit to window for the active layer or the overlay
    void PreviewWidget::setFitToWindow(bool enabled)
    {
        ViewportState& state = viewportStateForLayer(viewportControlLayerKey());
        if (state.fitToWindow == enabled)
        {
            return;
        }
        state.fitToWindow = enabled;
        if (state.fitToWindow)
        {
            state.offset = QPoint();
        }
        emit fitToWindowChanged(state.fitToWindow);
        update();
    }

    bool PreviewWidget::isFitToWindow() const
    {
        return viewportStateForLayer(viewportControlLayerKey()).fitToWindow;
    }

    // Sets whether the calibrated scale bar is drawn on preview
    void PreviewWidget::setScaleBarVisible(bool visible)
    {
        if (m_scaleBarVisible == visible)
        {
            return;
        }
        m_scaleBarVisible = visible;
        emit scaleBarVisibilityChanged(m_scaleBarVisible);
        update();
    }

    bool PreviewWidget::isScaleBarVisible() const
    {
        return m_scaleBarVisible;
    }

    // Sets whether overexposure and underexposure clipping warning is active
    void PreviewWidget::setClippingWarningEnabled(bool enabled)
    {
        if (m_clippingWarning == enabled)
        {
            return;
        }
        m_clippingWarning = enabled;
        emit clippingWarningChanged(m_clippingWarning);
        update();
    }

    bool PreviewWidget::isClippingWarningEnabled() const
    {
        return m_clippingWarning;
    }

    // The mode of the active layer, or the default for the layers when none is active
    void PreviewWidget::setViewDimensionMode(ViewDimensionMode mode)
    {
        if (!m_activeLayerKey.isEmpty())
        {
            setLayerDimensionMode(m_activeLayerKey, mode);
            return;
        }
        if (m_viewDimensionMode == mode)
        {
            return;
        }
        m_viewDimensionMode = mode;
        m_surfaceOrbiting = false;
        m_surfacePanning = false;
        m_surfaceLayerKey.clear();
        restoreToolCursor();
        emit viewDimensionModeChanged(m_viewDimensionMode);
        update();
    }

    // Shows one layer as an image or as a surface, whatever the other layers are shown as
    void PreviewWidget::setLayerDimensionMode(const QString& layerKey, ViewDimensionMode mode)
    {
        if (layerKey.isEmpty() || layerDimensionMode(layerKey) == mode)
        {
            return;
        }
        m_layerDimensionModes.insert(layerKey, mode);
        m_surfaceOrbiting = false;
        m_surfacePanning = false;
        m_surfaceLayerKey.clear();
        restoreToolCursor();
        // Layers shown in different ways each need a place of their own
        if (m_layerLayoutMode == LayerLayoutMode::Overlay && visibleLayerKeys().size() > 1)
        {
            setLayerLayoutMode(LayerLayoutMode::SideBySide);
        }
        if (layerKey == m_activeLayerKey)
        {
            emit viewDimensionModeChanged(mode);
        }
        update();
    }

    // The mode of the layer that has the place under a point
    PreviewWidget::ViewDimensionMode PreviewWidget::modeAt(const QPoint& widgetPos) const
    {
        if (m_layerDimensionModes.isEmpty())
        {
            return m_viewDimensionMode;
        }
        QMap<QString, FrameSourceState> frameSources;
        std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
        std::vector<RenderItem> renderItems;
        buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);
        ViewDimensionMode found = m_viewDimensionMode;
        for (const RenderItem& item : renderItems)
        {
            if (item.area.contains(widgetPos))
            {
                found = layerDimensionMode(item.layerKey);
                if (item.layerKey == m_activeLayerKey)
                {
                    break;
                }
            }
        }
        return found;
    }

    void PreviewWidget::set3dZScale(float scale)
    {
        const float nextScale = qBound(0.01f, scale, 10.0f);
        if (qFuzzyCompare(m_zScale, nextScale))
        {
            return;
        }
        m_zScale = nextScale;
        emit threeDimensionalZScaleChanged(m_zScale);
        update();
    }

    void PreviewWidget::reset3dCamera()
    {
        if (m_activeLayerKey.isEmpty())
        {
            return;
        }
        Camera3dState& camera = cameraForLayer(m_activeLayerKey);
        camera = Camera3dState{};
        update();
    }

    PreviewWidget::Camera3dState& PreviewWidget::cameraForLayer(const QString& layerKey)
    {
        return m_layerCameras3d[layerKey];
    }

    const PreviewWidget::Camera3dState& PreviewWidget::cameraForLayer(
        const QString& layerKey) const
    {
        return m_layerCameras3d.constFind(layerKey).value();
    }

    QString PreviewWidget::layerKeyAt3dPosition(const QPoint& widgetPos) const
    {
        QMap<QString, FrameSourceState> frameSources;
        std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
        std::vector<RenderItem> renderItems;
        buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);
        for (const RenderItem& item : renderItems)
        {
            if (item.layerKey == m_activeLayerKey && item.area.contains(widgetPos))
            {
                return item.layerKey;
            }
        }
        for (const RenderItem& item : renderItems)
        {
            if (item.area.contains(widgetPos))
            {
                return item.layerKey;
            }
        }
        return {};
    }

    void PreviewWidget::set3dWireframeEnabled(bool enabled)
    {
        if (m_wireframe3d == enabled)
        {
            return;
        }
        m_wireframe3d = enabled;
        emit threeDimensionalWireframeChanged(m_wireframe3d);
        update();
    }

    void PreviewWidget::setThreeDimensionalColorbarVisible(bool visible)
    {
        if (m_threeDimensionalColorbarVisible == visible)
        {
            return;
        }
        m_threeDimensionalColorbarVisible = visible;
        emit threeDimensionalColorbarVisibilityChanged(visible);
        update();
    }

    void PreviewWidget::setActiveLayerKey(const QString& key)
    {
        if (m_activeLayerKey == key)
        {
            return;
        }
        const ViewDimensionMode previousMode = layerDimensionMode(m_activeLayerKey);
        m_activeLayerKey = key;
        if (layerDimensionMode(key) != previousMode)
        {
            emit viewDimensionModeChanged(layerDimensionMode(key));
        }
        updateSliceBar();
        update();
    }

    // Sets the callback providing pixel size in micrometers per layer
    void PreviewWidget::setPixelSizeCallback(std::function<double(const QString&)> callback)
    {
        m_pixelSizeCallback = std::move(callback);
        update();
    }

    // Refreshes placeholder state and schedules repaint
    void PreviewWidget::updateImageDisplay()
    {
        bool hasDisplayableFrame = false;
        {
            QMutexLocker lock(&m_mutex);
            for (auto it = m_frameSources.constBegin(); it != m_frameSources.constEnd(); ++it)
            {
                const FrameSourceState& frameState = it.value();
                if (frameState.rawFrame.isValid() || frameState.processedFrame.isValid())
                {
                    hasDisplayableFrame = true;
                    break;
                }
            }
        }

        m_placeholderText = QStringLiteral("No image loaded\nClick 'Start Preview' to view the camera feed");
        if (hasDisplayableFrame && visibleLayerKeys().isEmpty())
        {
            m_placeholderText = QStringLiteral("No layer visible");
        }
        updateSliceBarGeometry();
        update();
    }

    // Copies frame source state under the preview mutex
    QMap<QString, PreviewWidget::FrameSourceState> PreviewWidget::snapshotFrameSources() const
    {
        QMap<QString, FrameSourceState> frameSources;
        {
            QMutexLocker lock(&m_mutex);
            frameSources = m_frameSources;
        }
        for (auto it = frameSources.begin(); it != frameSources.end(); ++it)
        {
            const ImageSceneModel::SourceDisplayTransform transform =
                m_sceneModel->sourceDisplayTransform(it.key());
            it->offsetX = transform.offsetX;
            it->offsetY = transform.offsetY;
            it->flipX = transform.flipX;
            it->flipY = transform.flipY;
            it->zoomPercent = transform.zoomPercent;
        }
        return frameSources;
    }

    // Builds render metadata for sources with displayable frames
    std::vector<PreviewWidget::FrameSourceRenderInfo> PreviewWidget::buildFrameSourceRenderInfos(
        const QMap<QString, FrameSourceState>& frameSources) const
    {
        std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
        for (auto it = frameSources.constBegin(); it != frameSources.constEnd(); ++it)
        {
            const QString& sourceId = it.key();
            const FrameSourceState& frameState = it.value();
            const bool hasProcessedFrame = frameState.processedFrame.isValid();
            const bool hasRawFrameNow = frameState.rawFrame.isValid();
            if (hasProcessedFrame || hasRawFrameNow)
            {
                frameSourceRenderInfos.push_back({sourceId, &frameState, hasProcessedFrame, hasRawFrameNow});
            }
        }
        return frameSourceRenderInfos;
    }

    // Builds a complete render snapshot for painting or hit testing
    void PreviewWidget::buildRenderSnapshot(QMap<QString, FrameSourceState>& frameSources,
                                            std::vector<FrameSourceRenderInfo>& frameSourceRenderInfos,
                                            std::vector<RenderItem>& renderItems) const
    {
        frameSources = snapshotFrameSources();
        frameSourceRenderInfos = buildFrameSourceRenderInfos(frameSources);
        renderItems = buildRenderItems(frameSourceRenderInfos);
    }

    // Resolves the displayed image rectangle for one layer
    bool PreviewWidget::resolveDisplayGeometry(const FrameSourceState& frameState,
                                               bool processed,
                                               const QString& layerKey,
                                               const QRect& area,
                                               QRect& displayRect,
                                               QSize& imageSize) const
    {
        const ImageFrame& frame = processed ? frameState.processedFrame : frameState.rawFrame;
        if (!frame.isValid())
        {
            return false;
        }
        imageSize = frame.size();
        displayRect = targetRectForImageSize(imageSize, frameState, layerKey, area);
        return displayRect.width() > 0 && displayRect.height() > 0;
    }

    // Resolves the displayed geometry for one active layer
    bool PreviewWidget::resolveLayerDisplayGeometry(const QString& layerKey,
                                                    FrameSourceState& frameState,
                                                    bool& processed,
                                                    QRect& itemArea,
                                                    QRect& displayRect,
                                                    QSize& imageSize) const
    {
        QMap<QString, FrameSourceState> frameSources;
        std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
        std::vector<RenderItem> renderItems;
        buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);

        for (const RenderItem& item : renderItems)
        {
            if (item.layerKey != layerKey)
            {
                continue;
            }

            frameState = *item.info->frameState;
            processed = item.processed;
            itemArea = item.area;
            return resolveDisplayGeometry(frameState, processed, layerKey, itemArea, displayRect, imageSize);
        }

        return false;
    }

    // Maps one widget position into image coordinates
    bool PreviewWidget::mapWidgetPositionToImage(const FrameSourceState& frameState,
                                                 bool processed,
                                                 const QString& layerKey,
                                                 const QRect& area,
                                                 const QPoint& widgetPos,
                                                 QPoint& imagePos) const
    {
        QRect displayRect;
        QSize imageSize;
        if (!resolveDisplayGeometry(frameState, processed, layerKey, area, displayRect, imageSize)
            || !displayRect.contains(widgetPos))
        {
            return false;
        }

        const int imgW = imageSize.width();
        const int imgH = imageSize.height();
        const double scaleX = imgW / static_cast<double>(displayRect.width());
        const double scaleY = imgH / static_cast<double>(displayRect.height());
        int x = static_cast<int>((widgetPos.x() - displayRect.x()) * scaleX);
        int y = static_cast<int>((widgetPos.y() - displayRect.y()) * scaleY);
        x = qBound(0, x, imgW - 1);
        y = qBound(0, y, imgH - 1);
        if (frameState.flipX)
        {
            x = (imgW - 1) - x;
        }
        if (frameState.flipY)
        {
            y = (imgH - 1) - y;
        }
        imagePos = QPoint(x, y);
        return true;
    }

    // Maps one widget rectangle into image rectangle bounds
    bool PreviewWidget::mapWidgetRectToImage(const FrameSourceState& frameState,
                                             bool processed,
                                             const QString& layerKey,
                                             const QRect& area,
                                             const QRect& widgetRect,
                                             QRect& imageRect) const
    {
        QRect displayRect;
        QSize imageSize;
        if (!resolveDisplayGeometry(frameState, processed, layerKey, area, displayRect, imageSize))
        {
            return false;
        }

        const QRect clippedRect = widgetRect.normalized().intersected(displayRect);
        if (clippedRect.isEmpty())
        {
            return false;
        }

        const int imgW = imageSize.width();
        const int imgH = imageSize.height();
        const double scaleX = imgW / static_cast<double>(displayRect.width());
        const double scaleY = imgH / static_cast<double>(displayRect.height());

        int x0 = qFloor((clippedRect.left() - displayRect.left()) * scaleX);
        int y0 = qFloor((clippedRect.top() - displayRect.top()) * scaleY);
        int x1 = qCeil((clippedRect.right() + 1 - displayRect.left()) * scaleX);
        int y1 = qCeil((clippedRect.bottom() + 1 - displayRect.top()) * scaleY);
        x0 = qBound(0, x0, imgW);
        y0 = qBound(0, y0, imgH);
        x1 = qBound(0, x1, imgW);
        y1 = qBound(0, y1, imgH);

        if (frameState.flipX)
        {
            const int flippedX0 = imgW - x1;
            const int flippedX1 = imgW - x0;
            x0 = flippedX0;
            x1 = flippedX1;
        }
        if (frameState.flipY)
        {
            const int flippedY0 = imgH - y1;
            const int flippedY1 = imgH - y0;
            y0 = flippedY0;
            y1 = flippedY1;
        }

        const int width = x1 - x0;
        const int height = y1 - y0;
        if (width <= 0 || height <= 0)
        {
            return false;
        }

        imageRect = QRect(x0, y0, width, height);
        return true;
    }

    // Maps one image coordinate into widget coordinates
    bool PreviewWidget::mapImagePositionToWidget(const FrameSourceState& frameState,
                                                 bool processed,
                                                 const QString& layerKey,
                                                 const QRect& area,
                                                 const QPoint& imagePos,
                                                 QPoint& widgetPos) const
    {
        QRect displayRect;
        QSize imageSize;
        if (!resolveDisplayGeometry(frameState, processed, layerKey, area, displayRect, imageSize))
        {
            return false;
        }

        const int imgW = imageSize.width();
        const int imgH = imageSize.height();
        if (imagePos.x() < 0 || imagePos.y() < 0 || imagePos.x() >= imgW || imagePos.y() >= imgH)
        {
            return false;
        }

        int x = imagePos.x();
        int y = imagePos.y();
        if (frameState.flipX)
        {
            x = (imgW - 1) - x;
        }
        if (frameState.flipY)
        {
            y = (imgH - 1) - y;
        }

        const double scaleX = displayRect.width() / static_cast<double>(imgW);
        const double scaleY = displayRect.height() / static_cast<double>(imgH);
        widgetPos = QPoint(qRound(displayRect.x() + (x + 0.5) * scaleX),
                           qRound(displayRect.y() + (y + 0.5) * scaleY));
        return true;
    }

    // Shows placeholder text above the OpenGL surface
    void PreviewWidget::showPlaceholder(const QString& text)
    {
        m_placeholderLabel->setText(
            text.isEmpty() ? QStringLiteral("No image loaded") : text);
        m_placeholderLabel->show();
        m_placeholderLabel->raise();
    }

    // Draws one image-space markup over one render item
    bool PreviewWidget::drawMarkup(QPainter& painter,
                                   const ImageSceneModel::Markup& markup,
                                   const RenderItem& item) const
    {
        if (item.layerKey != markup.layerKey || !markup.visible)
        {
            return false;
        }
        QRect displayRect;
        QSize imageSize;
        if (!resolveDisplayGeometry(*item.info->frameState,
                                    item.processed,
                                    item.layerKey,
                                    item.area,
                                    displayRect,
                                    imageSize))
        {
            return false;
        }
        const QRect imageBounds(QPoint(0, 0), imageSize);
        const auto toWidget = [this, &item](const QPoint& imagePos, QPoint& widgetPos)
        {
            return mapImagePositionToWidget(*item.info->frameState,
                                            item.processed,
                                            item.layerKey,
                                            item.area,
                                            imagePos,
                                            widgetPos);
        };

        QPen linePen(QColor(255, 210, 0));
        linePen.setWidth(markup.selected ? 3 : 2);
        QPen rectPen(QColor(0, 220, 180));
        rectPen.setWidth(markup.selected ? 3 : 2);
        painter.setBrush(Qt::NoBrush);

        if (markup.type == ImageSceneModel::MarkupType::Line)
        {
            QPoint startImage;
            QPoint endImage;
            if (!clipLineToRect(markup.start, markup.end, imageBounds, startImage, endImage))
            {
                return false;
            }
            QPoint startWidget;
            QPoint endWidget;
            if (!toWidget(startImage, startWidget)
                || !toWidget(endImage, endWidget))
            {
                return false;
            }

            QPen pen = linePen;
            if (markup.role == ImageSceneModel::MarkupRole::CrossSection && item.processed)
            {
                pen.setStyle(Qt::DashLine);
            }
            painter.setPen(pen);
            painter.drawLine(startWidget, endWidget);
            if (!markup.label.isEmpty())
            {
                painter.drawText(startWidget + QPoint(4, -4), markup.label);
            }
            return true;
        }

        if (markup.type == ImageSceneModel::MarkupType::Point)
        {
            QPoint center;
            if (!imageBounds.contains(markup.start)
                || !toWidget(markup.start, center))
            {
                return false;
            }
            // A cross with a ring, so it stays visible on both bright and dark areas
            painter.setPen(linePen);
            const int arm = markup.selected ? 7 : 5;
            painter.drawLine(center + QPoint(-arm, 0), center + QPoint(arm, 0));
            painter.drawLine(center + QPoint(0, -arm), center + QPoint(0, arm));
            painter.drawEllipse(center, 2, 2);
            if (!markup.label.isEmpty())
            {
                painter.drawText(center + QPoint(8, -8), markup.label);
            }
            return true;
        }

        if (markup.type == ImageSceneModel::MarkupType::Polygon)
        {
            QPolygon widgetPolygon;
            for (const QPoint& corner : markup.points)
            {
                QPoint widgetCorner;
                if (!toWidget(corner, widgetCorner))
                {
                    return false;
                }
                widgetPolygon << widgetCorner;
            }
            if (widgetPolygon.size() < 3)
            {
                return false;
            }
            painter.setPen(rectPen);
            painter.drawPolygon(widgetPolygon);
            if (markup.selected)
            {
                // The corners can be dragged
                for (const QPoint& corner : widgetPolygon)
                {
                    painter.drawRect(QRect(corner - QPoint(3, 3), QSize(6, 6)));
                }
            }
            if (!markup.label.isEmpty())
            {
                painter.drawText(widgetPolygon.first() + QPoint(4, -4), markup.label);
            }
            return true;
        }

        if (markup.type == ImageSceneModel::MarkupType::Rect
            || markup.type == ImageSceneModel::MarkupType::Ellipse)
        {
            QPoint topLeft;
            QPoint bottomRight;
            const QRect imageRect = markup.rect.normalized().intersected(imageBounds);
            if (imageRect.isEmpty())
            {
                return false;
            }
            if (!toWidget(imageRect.topLeft(), topLeft)
                || !toWidget(imageRect.bottomRight(), bottomRight))
            {
                return false;
            }

            QPen pen = rectPen;
            if (markup.role == ImageSceneModel::MarkupRole::Roi)
            {
                pen.setColor(QColor(0, 180, 255));
                pen.setStyle(Qt::DashLine);
            }
            painter.setPen(pen);
            const QRect widgetRect = QRect(topLeft, bottomRight).normalized();
            if (markup.type == ImageSceneModel::MarkupType::Ellipse)
            {
                painter.drawEllipse(widgetRect);
            }
            else
            {
                painter.drawRect(widgetRect);
            }
            if (!markup.label.isEmpty())
            {
                painter.drawText(widgetRect.topLeft() + QPoint(4, -4), markup.label);
            }
            return true;
        }

        return false;
    }

    // Draws persisted markups over their target layers
    void PreviewWidget::drawMarkups(QPainter& painter, const std::vector<RenderItem>& renderItems) const
    {
        if (!m_sceneModel->hasMarkups())
        {
            return;
        }

        for (const ImageSceneModel::Markup& markup : m_sceneModel->markups())
        {
            for (const RenderItem& item : renderItems)
            {
                if (drawMarkup(painter, markup, item))
                {
                    break;
                }
            }
        }
    }

    // Draws the shape being dragged through the same markup renderer
    void PreviewWidget::drawActiveInteractionMarkup(QPainter& painter,
                                                    const std::vector<RenderItem>& renderItems) const
    {
        if (m_draft.polygonActive || (m_draft.dragging && m_draft.type == ImageSceneModel::MarkupType::Polygon))
        {
            // The corners clicked so far, and a dashed edge from the last one to the pointer
            painter.save();
            QPen pen(QColor(0, 220, 180));
            pen.setWidth(2);
            painter.setPen(pen);
            painter.setBrush(Qt::NoBrush);
            for (int index = 1; index < m_draft.vertices.size(); ++index)
            {
                painter.drawLine(m_draft.vertices.at(index - 1), m_draft.vertices.at(index));
            }
            if (m_draft.polygonActive)
            {
                QPen dashed = pen;
                dashed.setStyle(Qt::DashLine);
                painter.setPen(dashed);
                painter.drawLine(m_draft.vertices.last(), m_draft.end);
                painter.setPen(pen);
                for (const QPoint& vertex : m_draft.vertices)
                {
                    painter.drawRect(QRect(vertex - QPoint(3, 3), QSize(6, 6)));
                }
            }
            if (m_draft.vertices.size() >= 3
                && QLineF(QPointF(m_draft.end), QPointF(m_draft.vertices.first())).length() <= 8.0)
            {
                // Clicking here closes the polygon
                painter.drawEllipse(m_draft.vertices.first(), 8, 8);
            }
            painter.restore();
            return;
        }
        ImageSceneModel::Markup markup;
        if (!m_draft.dragging || !draftImageMarkup(markup))
        {
            return;
        }
        markup.selected = true;
        for (const RenderItem& item : renderItems)
        {
            if (drawMarkup(painter, markup, item))
            {
                return;
            }
        }
    }

    // Draws a calibrated scale bar overlay in the corner of visible image areas
    void PreviewWidget::drawScaleBar(QPainter& painter, const std::vector<RenderItem>& renderItems) const
    {
        if (renderItems.empty())
        {
            return;
        }

        QSet<QRect> drawnAreas;
        for (const RenderItem& item : renderItems)
        {
            if (drawnAreas.contains(item.area))
            {
                continue;
            }

            QRect displayRect;
            QSize imageSize;
            if (!resolveDisplayGeometry(*item.info->frameState,
                                        item.processed,
                                        item.layerKey,
                                        item.area,
                                        displayRect,
                                        imageSize))
            {
                continue;
            }

            const double pixelSize = m_pixelSizeCallback ? m_pixelSizeCallback(item.layerKey) : 0.0;
            if (pixelSize <= 0.0)
            {
                continue;
            }

            const double pixelsPerImagePixel = static_cast<double>(displayRect.width()) / static_cast<double>(imageSize.width());
            const double screenPixelsPerUm = pixelsPerImagePixel / pixelSize;
            if (screenPixelsPerUm <= 1e-6)
            {
                continue;
            }

            const double targetUm = 80.0 / screenPixelsPerUm;
            static const double niceSteps[] = {
                0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0, 20.0, 25.0, 50.0,
                100.0, 200.0, 250.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0, 25000.0, 50000.0
            };

            double bestUm = niceSteps[0];
            double minDiff = std::abs(targetUm - bestUm);
            for (double step : niceSteps)
            {
                const double diff = std::abs(targetUm - step);
                if (diff < minDiff)
                {
                    minDiff = diff;
                    bestUm = step;
                }
            }

            const int barWidthPx = static_cast<int>(std::round(bestUm * screenPixelsPerUm));
            if (barWidthPx < 10 || barWidthPx > displayRect.width() - 20)
            {
                continue;
            }

            QString labelText;
            if (bestUm >= 1000.0)
            {
                labelText = QString::number(bestUm / 1000.0, 'g', 3) + QStringLiteral(" mm");
            }
            else if (bestUm >= 1.0)
            {
                labelText = QString::number(bestUm, 'g', 3) + QStringLiteral(" um");
            }
            else
            {
                labelText = QString::number(bestUm * 1000.0, 'g', 3) + QStringLiteral(" nm");
            }

            painter.save();
            painter.setRenderHint(QPainter::Antialiasing, true);

            QFont font = painter.font();
            font.setPointSize(9);
            font.setBold(true);
            painter.setFont(font);

            const QFontMetrics fm(font);
            const int textWidth = fm.horizontalAdvance(labelText);
            const int boxWidth = std::max(barWidthPx, textWidth) + 16;
            const int boxHeight = fm.height() + 14;

            const int margin = 12;
            const int boxX = displayRect.right() - boxWidth - margin;
            const int boxY = displayRect.bottom() - boxHeight - margin;
            const QRect boxRect(boxX, boxY, boxWidth, boxHeight);

            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor(0, 0, 0, 160));
            painter.drawRoundedRect(boxRect, 4, 4);

            painter.setPen(Qt::white);
            const QRect textRect(boxX, boxY + 2, boxWidth, fm.height());
            painter.drawText(textRect, Qt::AlignCenter, labelText);

            const int barX = boxX + (boxWidth - barWidthPx) / 2;
            const int barY = boxY + fm.height() + 6;
            QPen linePen(Qt::white, 3, Qt::SolidLine, Qt::RoundCap);
            painter.setPen(linePen);
            painter.drawLine(barX, barY, barX + barWidthPx, barY);

            painter.restore();
            drawnAreas.insert(item.area);
        }
    }

    // Marks, in the other linked tiles, the image pixel under the cursor
    void PreviewWidget::drawLinkedCursor(QPainter& painter, const std::vector<RenderItem>& renderItems) const
    {
        if (!m_viewLinked || m_layerLayoutMode != LayerLayoutMode::SideBySide || !underMouse())
        {
            return;
        }
        struct Tile
        {
            QRect area;
            QRect displayRect;
            QSize imageSize;
        };
        std::vector<Tile> tiles;
        for (const RenderItem& item : renderItems)
        {
            Tile tile{item.area, {}, {}};
            if (resolveDisplayGeometry(*item.info->frameState, item.processed, item.layerKey,
                                       item.area, tile.displayRect, tile.imageSize))
            {
                tiles.push_back(tile);
            }
        }
        const QPoint cursor = mapFromGlobal(QCursor::pos());
        const auto hovered = std::find_if(tiles.begin(), tiles.end(), [&cursor](const Tile& tile)
        {
            return tile.area.contains(cursor) && tile.displayRect.contains(cursor);
        });
        if (hovered == tiles.end())
        {
            return;
        }
        const QPointF pixel(
            (cursor.x() - hovered->displayRect.x()) * hovered->imageSize.width()
                / static_cast<double>(hovered->displayRect.width()),
            (cursor.y() - hovered->displayRect.y()) * hovered->imageSize.height()
                / static_cast<double>(hovered->displayRect.height()));

        painter.save();
        painter.setRenderHint(QPainter::Antialiasing, false);
        for (const Tile& tile : tiles)
        {
            if (tile.area == hovered->area)
            {
                continue;
            }
            const QPoint mark(
                tile.displayRect.x() + qRound(pixel.x() * tile.displayRect.width() / tile.imageSize.width()),
                tile.displayRect.y() + qRound(pixel.y() * tile.displayRect.height() / tile.imageSize.height()));
            if (!tile.area.contains(mark))
            {
                continue;
            }
            painter.setClipRect(tile.area);
            for (const QColor& color : {QColor(0, 0, 0, 160), QColor(0, 200, 255)})
            {
                const int width = color.alpha() == 255 ? 1 : 3;
                painter.setPen(QPen(color, width));
                painter.drawLine(mark.x() - 10, mark.y(), mark.x() - 3, mark.y());
                painter.drawLine(mark.x() + 3, mark.y(), mark.x() + 10, mark.y());
                painter.drawLine(mark.x(), mark.y() - 10, mark.x(), mark.y() - 3);
                painter.drawLine(mark.x(), mark.y() + 3, mark.x(), mark.y() + 10);
            }
        }
        painter.restore();
    }

    // Draws tile names and active border outlines in Grid View
    void PreviewWidget::drawTileLabelsAndBadges(QPainter& painter, const std::vector<RenderItem>& renderItems) const
    {
        if (renderItems.empty())
        {
            return;
        }
        painter.save();
        painter.setRenderHint(QPainter::Antialiasing);

        // A named "Segoe UI" is missing on macOS, where Qt scanned every font family alias before
        // falling back, so the labels take the system UI font like the scale bar
        QFont font = painter.font();
        font.setPointSize(9);
        painter.setFont(font);
        const QFontMetrics fm(font);
        const bool overlay = m_layerLayoutMode == LayerLayoutMode::Overlay
                             && renderItems.size() > 1;
        bool overlayBadgeDrawn = false;
        // The overlay is labeled by one layer. When the active layer is hidden it is not among the
        // items, and the first shown layer takes the label, or the overlay would have none.
        const QString overlayLabelKey = activeItemOr(renderItems, renderItems.front()).layerKey;

        for (const auto& item : renderItems)
        {
            if (overlay)
            {
                if (item.layerKey != overlayLabelKey)
                {
                    continue;
                }
                if (overlayBadgeDrawn)
                {
                    continue;
                }
            }

            if (!m_activeLayerKey.isEmpty() && item.layerKey == m_activeLayerKey && renderItems.size() > 1)
            {
                painter.setPen(QPen(QColor(0, 200, 255, 200), 2));
                painter.setBrush(Qt::NoBrush);
                painter.drawRect(item.area.adjusted(1, 1, -1, -1));
            }

            if (m_layerLayoutMode == LayerLayoutMode::SideBySide || renderItems.size() > 1)
            {
                const QString name = layerName(item.layerKey);
                const int frameW = item.processed ? item.info->frameState->processedFrame.width : item.info->frameState->rawFrame.width;
                const int frameH = item.processed ? item.info->frameState->processedFrame.height : item.info->frameState->rawFrame.height;
                const QString labelText = (frameW > 0 && frameH > 0)
                                              ? QString("%1 (%2x%3)").arg(name).arg(frameW).arg(frameH)
                                              : name;
                const int textWidth = fm.horizontalAdvance(labelText);
                const QRect badgeRect(item.area.left() + 8, item.area.top() + 8, textWidth + 14, fm.height() + 6);

                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor(15, 18, 22, 180));
                painter.drawRoundedRect(badgeRect, 4, 4);

                painter.setPen(QColor(230, 235, 240));
                painter.drawText(badgeRect, Qt::AlignCenter, labelText);
                overlayBadgeDrawn = true;
            }
        }
        painter.restore();
    }

    bool PreviewWidget::markupAtWidgetPosition(const QPoint& widgetPos,
                                               ImageSceneModel::Markup& outMarkup,
                                               PreviewInteractionTarget& outTarget,
                                               MarkupEditMode& outEditMode,
                                               int* outVertexIndex) const
    {
        if (outVertexIndex)
        {
            *outVertexIndex = -1;
        }
        if (!m_sceneModel->hasMarkups())
        {
            return false;
        }

        QMap<QString, FrameSourceState> frameSources;
        std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
        std::vector<RenderItem> renderItems;
        buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);

        const QList<ImageSceneModel::Markup> markups = m_sceneModel->markups();
        for (int markupIndex = markups.size() - 1; markupIndex >= 0; --markupIndex)
        {
            const ImageSceneModel::Markup& markup = markups.at(markupIndex);
            if (!markup.visible)
            {
                continue;
            }

            for (const RenderItem& item : renderItems)
            {
                if (item.layerKey != markup.layerKey)
                {
                    continue;
                }

                QRect displayRect;
                QSize imageSize;
                if (!resolveDisplayGeometry(*item.info->frameState,
                                            item.processed,
                                            item.layerKey,
                                            item.area,
                                            displayRect,
                                            imageSize)
                    || !displayRect.contains(widgetPos))
                {
                    continue;
                }

                const auto toWidget = [this, &item](const QPoint& markupPos, QPoint& widgetPoint)
                {
                    return mapImagePositionToWidget(*item.info->frameState,
                                                    item.processed,
                                                    item.layerKey,
                                                    item.area,
                                                    markupPos,
                                                    widgetPoint);
                };
                QPoint imagePos;
                if (!mapWidgetPositionToImage(*item.info->frameState,
                                               item.processed,
                                               item.layerKey,
                                               item.area,
                                               widgetPos,
                                               imagePos))
                {
                    continue;
                }

                if (markup.type == ImageSceneModel::MarkupType::Line)
                {
                    QPoint startWidget;
                    QPoint endWidget;
                    if (!toWidget(markup.start, startWidget)
                        || !toWidget(markup.end, endWidget))
                    {
                        continue;
                    }
                    if (QLineF(QPointF(widgetPos), QPointF(startWidget)).length() <= 8.0)
                    {
                        outEditMode = MarkupEditMode::LineStart;
                    }
                    else if (QLineF(QPointF(widgetPos), QPointF(endWidget)).length() <= 8.0)
                    {
                        outEditMode = MarkupEditMode::LineEnd;
                    }
                    else if (pointSegmentDistance(widgetPos, startWidget, endWidget) <= 6.0)
                    {
                        outEditMode = MarkupEditMode::Move;
                    }
                    else
                    {
                        continue;
                    }
                }
                else if (markup.type == ImageSceneModel::MarkupType::Point)
                {
                    QPoint center;
                    if (!toWidget(markup.start, center)
                        || QLineF(QPointF(widgetPos), QPointF(center)).length() > 8.0)
                    {
                        continue;
                    }
                    outEditMode = MarkupEditMode::Move;
                }
                else if (markup.type == ImageSceneModel::MarkupType::Polygon)
                {
                    QPolygon widgetPolygon;
                    bool mappedAll = true;
                    for (const QPoint& corner : markup.points)
                    {
                        QPoint widgetCorner;
                        mappedAll = mappedAll
                            && toWidget(corner, widgetCorner);
                        widgetPolygon << widgetCorner;
                    }
                    if (!mappedAll || widgetPolygon.size() < 3)
                    {
                        continue;
                    }
                    int nearCorner = -1;
                    for (int cornerIndex = 0; cornerIndex < widgetPolygon.size(); ++cornerIndex)
                    {
                        if (QLineF(QPointF(widgetPos), QPointF(widgetPolygon.at(cornerIndex))).length() <= 8.0)
                        {
                            nearCorner = cornerIndex;
                            break;
                        }
                    }
                    bool nearEdge = false;
                    for (int cornerIndex = 0; cornerIndex < widgetPolygon.size() && !nearEdge; ++cornerIndex)
                    {
                        nearEdge = pointSegmentDistance(widgetPos,
                                                        widgetPolygon.at(cornerIndex),
                                                        widgetPolygon.at((cornerIndex + 1) % widgetPolygon.size()))
                            <= 6.0;
                    }
                    if (nearCorner >= 0)
                    {
                        outEditMode = MarkupEditMode::PolygonVertex;
                        if (outVertexIndex)
                        {
                            *outVertexIndex = nearCorner;
                        }
                    }
                    else if (nearEdge || widgetPolygon.containsPoint(widgetPos, Qt::OddEvenFill))
                    {
                        outEditMode = MarkupEditMode::Move;
                    }
                    else
                    {
                        continue;
                    }
                }
                else if (markup.type == ImageSceneModel::MarkupType::Rect
                         || markup.type == ImageSceneModel::MarkupType::Ellipse)
                {
                    QPoint topLeft;
                    QPoint bottomRight;
                    if (!toWidget(markup.rect.normalized().topLeft(), topLeft)
                        || !toWidget(markup.rect.normalized().bottomRight(), bottomRight))
                    {
                        continue;
                    }
                    const QRect widgetRect = QRect(topLeft, bottomRight).normalized();
                    if (QLineF(QPointF(widgetPos), QPointF(widgetRect.topLeft())).length() <= 8.0)
                    {
                        outEditMode = MarkupEditMode::RectTopLeft;
                    }
                    else if (QLineF(QPointF(widgetPos), QPointF(widgetRect.topRight())).length() <= 8.0)
                    {
                        outEditMode = MarkupEditMode::RectTopRight;
                    }
                    else if (QLineF(QPointF(widgetPos), QPointF(widgetRect.bottomLeft())).length() <= 8.0)
                    {
                        outEditMode = MarkupEditMode::RectBottomLeft;
                    }
                    else if (QLineF(QPointF(widgetPos), QPointF(widgetRect.bottomRight())).length() <= 8.0)
                    {
                        outEditMode = MarkupEditMode::RectBottomRight;
                    }
                    else if (markup.type == ImageSceneModel::MarkupType::Ellipse)
                    {
                        // The ellipse and a margin of a few pixels around it
                        const double radiusX = widgetRect.width() / 2.0 + 6.0;
                        const double radiusY = widgetRect.height() / 2.0 + 6.0;
                        const double dx = (widgetPos.x() - widgetRect.center().x()) / radiusX;
                        const double dy = (widgetPos.y() - widgetRect.center().y()) / radiusY;
                        if (dx * dx + dy * dy <= 1.0)
                        {
                            outEditMode = MarkupEditMode::Move;
                        }
                        else
                        {
                            continue;
                        }
                    }
                    else if (widgetRect.adjusted(-6, -6, 6, 6).contains(widgetPos))
                    {
                        outEditMode = MarkupEditMode::Move;
                    }
                    else
                    {
                        continue;
                    }
                }
                else
                {
                    continue;
                }

                outMarkup = markup;
                outTarget.layerKey = item.layerKey;
                outTarget.sourceId = item.info->sourceId;
                outTarget.imagePos = imagePos;
                outTarget.itemArea = item.area;
                outTarget.processed = item.processed;
                outTarget.displayRect = displayRect;
                return true;
            }
        }

        return false;
    }

    void PreviewWidget::clearSelectedMarkups()
    {
        if (!m_sceneModel->hasMarkups())
        {
            return;
        }

        const QList<ImageSceneModel::Markup> markups = m_sceneModel->markups();
        for (const ImageSceneModel::Markup& markup : markups)
        {
            if (markup.selected)
            {
                m_sceneModel->remove(markup.id);
            }
        }
    }

    // Draws one render item into its assigned area
    void PreviewWidget::drawRenderItem(const RenderItem& item)
    {
        const FrameSourceState& frameState = *item.info->frameState;
        QRect displayRect;
        QSize imageSize;
        if (!resolveDisplayGeometry(frameState,
                                    item.processed,
                                    item.layerKey,
                                    item.area,
                                    displayRect,
                                    imageSize))
        {
            return;
        }

        drawFrameInRect(item.layerKey,
                        item.processed ? frameState.processedFrame : frameState.rawFrame,
                        item.processed ? frameState.processedRevision : frameState.rawRevision,
                        displayRect,
                        item.area,
                        frameState.flipX,
                        frameState.flipY,
                        item.display,
                        item.firstVisibleInArea);
    }

    // Draws one image layer as a GPU-displaced surface
    void PreviewWidget::draw3dSurface(const RenderItem& item,
                                      const Camera3dState& camera,
                                      const QRect& targetArea)
    {
        const FrameSourceState& frameState = *item.info->frameState;
        const ImageFrame& frame = item.processed ? frameState.processedFrame : frameState.rawFrame;
        const quint64 revision = item.processed ? frameState.processedRevision : frameState.rawRevision;
        const GLuint texture = ensureFrameTexture(item.layerKey, frame, revision);
        const GLint internalFormat = frame.isMono16() ? GL_R16 : GL_R8;
        const float sampleMax = internalFormat == GL_R16 ? 65535.0f : 255.0f;
        const float bitMax = static_cast<float>(qMax(1, frame.maxValue()));
        const float levelDomain = static_cast<float>(qMax(1, item.display.levelDomainMax));

        QMatrix4x4 projection;
        projection.perspective(45.0f,
                               static_cast<float>(targetArea.width())
                                   / static_cast<float>(targetArea.height()),
                               0.1f,
                               100.0f);
        QMatrix4x4 view;
        view.translate(camera.pan.x(), camera.pan.y(), -camera.distance);
        view.rotate(camera.pitch, 1.0f, 0.0f, 0.0f);
        view.rotate(camera.yaw, 0.0f, 0.0f, 1.0f);

        m_prog3d.bind();
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        m_prog3d.setUniformValue(m_u3dTex, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, m_colormapTexture);
        m_prog3d.setUniformValue(m_u3dColormapLut, 1);
        glActiveTexture(GL_TEXTURE0);

        m_prog3d.setUniformValue(m_u3dMvp, projection * view);
        m_prog3d.setUniformValue(m_u3dMinNorm,
                                 static_cast<float>(item.display.levelMin) / levelDomain);
        m_prog3d.setUniformValue(m_u3dMaxNorm,
                                 static_cast<float>(item.display.levelMax) / levelDomain);
        m_prog3d.setUniformValue(m_u3dTexNormScale, sampleMax / bitMax);
        m_prog3d.setUniformValue(m_u3dZScale, m_zScale);
        m_prog3d.setUniformValue(m_u3dGamma, static_cast<float>(item.display.gamma));
        m_prog3d.setUniformValue(m_u3dColormap, item.display.colormapIndex);
        m_prog3d.setUniformValue(m_u3dShowClipping, m_clippingWarning ? 1 : 0);
        m_prog3d.setUniformValue(m_u3dUvScale, frameState.flipX ? -1.0f : 1.0f,
                                 frameState.flipY ? 1.0f : -1.0f);
        m_prog3d.setUniformValue(m_u3dUvOffset, frameState.flipX ? 1.0f : 0.0f,
                                 frameState.flipY ? 0.0f : 1.0f);
        m_prog3d.setUniformValue(m_u3dLightDirection, QVector3D(-0.4f, 0.5f, 1.0f));

        glDisable(GL_BLEND);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LESS);
        m_gridVao.bind();
        if (m_wireframe3d)
        {
            m_gl3dFunctions.glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        }
        glDrawElements(GL_TRIANGLES,
                       m_gridElementCount,
                       GL_UNSIGNED_INT,
                       nullptr);
        if (m_wireframe3d)
        {
            m_gl3dFunctions.glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        }
        m_gridVao.release();
        glDisable(GL_DEPTH_TEST);
        m_prog3d.release();
    }

    QImage PreviewWidget::colormapStripImage(int colormapIndex, int height) const
    {
        const QStringList names = ImageSceneModel::supportedColormaps();
        const QByteArray lut = loadImageJLut(names[colormapIndex]);
        QImage strip(16, height, QImage::Format_RGB888);
        for (int y = 0; y < height; ++y)
        {
            const int lutIndex = 255 - (y * 255 / (height - 1));
            uchar* line = strip.scanLine(y);
            for (int x = 0; x < strip.width(); ++x)
            {
                line[3 * x] = static_cast<uchar>(lut[3 * lutIndex]);
                line[3 * x + 1] = static_cast<uchar>(lut[3 * lutIndex + 1]);
                line[3 * x + 2] = static_cast<uchar>(lut[3 * lutIndex + 2]);
            }
        }
        return strip;
    }

    void PreviewWidget::draw3dColorbar(QPainter& painter,
                                       const RenderItem& item,
                                       const QRect& viewportRect) const
    {
        const int panelWidth = 100;
        const int panelHeight = 220;
        const QRect panel(viewportRect.right() - panelWidth - 16,
                          viewportRect.center().y() - panelHeight / 2,
                          panelWidth,
                          panelHeight);
        const QRect strip(panel.x() + 10, panel.y() + 32, 16, 174);
        const QStringList names = ImageSceneModel::supportedColormaps();

        painter.save();
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(0, 0, 0, 160));
        painter.drawRoundedRect(panel, 5, 5);
        painter.drawImage(strip, colormapStripImage(item.display.colormapIndex, strip.height()));

        QFont font = painter.font();
        font.setPointSize(8);
        painter.setFont(font);
        painter.setPen(Qt::white);
        painter.drawText(QRect(panel.x() + 4, panel.y() + 7, panel.width() - 8, 18),
                         Qt::AlignCenter,
                         names[item.display.colormapIndex]);

        const QFontMetrics metrics(font);
        for (int tick = 0; tick < 5; ++tick)
        {
            const double fraction = static_cast<double>(tick) / 4.0;
            const int y = strip.top() + qRound(fraction * (strip.height() - 1));
            const double value = item.display.levelMax
                + (item.display.levelMin - item.display.levelMax) * fraction;
            painter.setPen(QPen(Qt::white, 1));
            painter.drawLine(strip.right() + 2, y, strip.right() + 7, y);
            painter.drawText(QRect(strip.right() + 10,
                                   y - metrics.height() / 2,
                                   panel.right() - strip.right() - 14,
                                   metrics.height()),
                             Qt::AlignLeft | Qt::AlignVCenter,
                             QString::number(value, 'f', 0));
        }
        painter.restore();
    }

    // Draws each surface layer into its own tile
    void PreviewWidget::drawSurfaceTiles(const std::vector<RenderItem>& items)
    {
        glEnable(GL_SCISSOR_TEST);
        for (const RenderItem& item : items)
        {
            applyScissorForRect(item.area);
            applyViewportForRect(item.area);
            glClear(GL_DEPTH_BUFFER_BIT);
            draw3dSurface(item, cameraForLayer(item.layerKey), item.area);
        }
        glDisable(GL_SCISSOR_TEST);
        applyViewportForRect(rect());
    }

    // Names each surface tile in a panel at its top and outlines the active one
    void PreviewWidget::drawSurfaceTileLabels(QPainter& painter,
                                              const std::vector<RenderItem>& items,
                                              const QString& titleFormat) const
    {
        for (const RenderItem& item : items)
        {
            const QRect panelRect = item.area.adjusted(8, 8, -8, -8)
                .intersected(QRect(item.area.x() + 8, item.area.y() + 8,
                                   qMax(0, item.area.width() - 16), 42));
            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor(0, 0, 0, 170));
            painter.drawRoundedRect(panelRect, 5, 5);
            painter.setPen(Qt::white);
            QFont font = painter.font();
            font.setBold(true);
            painter.setFont(font);
            painter.drawText(panelRect.adjusted(8, 4, -8, -4), Qt::AlignLeft | Qt::AlignVCenter,
                             titleFormat.arg(layerName(item.layerKey)));
            const bool active = item.layerKey == m_activeLayerKey;
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(active ? QColor(255, 220, 80) : QColor(220, 225, 230, 190), active ? 2 : 1));
            painter.drawRect(item.area.adjusted(1, 1, -2, -2));
        }
    }

    // The item of the active layer, or the given one when the active layer is not among them
    const PreviewWidget::RenderItem& PreviewWidget::activeItemOr(const std::vector<RenderItem>& items,
                                                                 const RenderItem& fallback) const
    {
        for (const RenderItem& item : items)
        {
            if (item.layerKey == m_activeLayerKey)
            {
                return item;
            }
        }
        return fallback;
    }

    // Updates the layer info summary text
    void PreviewWidget::updateLayerInfoDisplay()
    {
        if (m_layerFps.isEmpty())
        {
            emit layerInfoTextChanged(QStringLiteral("No image loaded"));
            return;
        }

        QStringList lines;
        QSet<QString> appendedKeys;
        const auto appendInfoLine = [this, &lines, &appendedKeys](const QString& key)
        {
            if (appendedKeys.contains(key))
            {
                return;
            }
            if (!m_layerFps.contains(key))
            {
                return;
            }
            scopeone::core::DocumentLayer layer;
            if (!m_sceneModel->findLayer(key, layer) || layer.width <= 0 || layer.height <= 0)
            {
                return;
            }
            appendedKeys.insert(key);
            const QString sourceId = ScopeOneCore::sourceIdFromLayerKey(key);
            if (m_staticSourceIds.contains(sourceId))
            {
                lines.append(QString("%1: %2×%3")
                             .arg(layerName(key))
                             .arg(layer.width)
                             .arg(layer.height));
                return;
            }

            lines.append(QString("%1: %2×%3 @ %4 FPS, %5 shown")
                         .arg(layerName(key))
                         .arg(layer.width)
                         .arg(layer.height)
                         .arg(m_layerFps.value(key), 0, 'f', 1)
                         .arg(m_layerDrawnFps.value(key), 0, 'f', 1));
        };

        for (const QString& cameraId : m_availableCameraIds)
        {
            appendInfoLine(previewLayerKey(cameraId, false));
            appendInfoLine(previewLayerKey(cameraId, true));
        }
        for (auto it = m_layerFps.constBegin(); it != m_layerFps.constEnd(); ++it)
        {
            appendInfoLine(it.key());
        }

        emit layerInfoTextChanged(lines.join(QStringLiteral("\n")));
    }

    // Resolves one widget point to the topmost matching preview item
    bool PreviewWidget::resolveInteractionTarget(const QPoint& widgetPos,
                                                 PreviewInteractionTarget& outTarget,
                                                 const QString& sourceId,
                                                 bool rawOnly,
                                                 const QString& layerKey) const
    {
        QMap<QString, FrameSourceState> frameSources;
        std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
        std::vector<RenderItem> renderItems;
        buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);
        const QString sourceFilter = sourceId.trimmed();
        const QString layerFilter = layerKey.trimmed();
        if (renderItems.empty())
        {
            return false;
        }

        for (auto it = renderItems.crbegin(); it != renderItems.crend(); ++it)
        {
            const RenderItem& item = *it;
            if (!layerFilter.isEmpty() && item.layerKey != layerFilter)
            {
                continue;
            }
            if (!sourceFilter.isEmpty() && item.info->sourceId != sourceFilter)
            {
                continue;
            }
            if (rawOnly && item.processed)
            {
                continue;
            }
            if (item.display.blending != Blending::Opaque && item.display.opacityPercent <= 0)
            {
                continue;
            }
            if (!item.area.contains(widgetPos))
            {
                continue;
            }

            const FrameSourceState& frameState = *item.info->frameState;
            QRect displayRect;
            QSize imageSize;
            if (!resolveDisplayGeometry(frameState,
                                        item.processed,
                                        item.layerKey,
                                        item.area,
                                        displayRect,
                                        imageSize)
                || !displayRect.contains(widgetPos))
            {
                continue;
            }

            QPoint imagePos;
            if (!mapWidgetPositionToImage(frameState,
                                          item.processed,
                                          item.layerKey,
                                          item.area,
                                          widgetPos,
                                          imagePos))
            {
                continue;
            }

            outTarget.layerKey = item.layerKey;
            outTarget.sourceId = item.info->sourceId;
            outTarget.imagePos = imagePos;
            outTarget.itemArea = item.area;
            outTarget.displayRect = displayRect;
            outTarget.processed = item.processed;
            return true;
        }

        return false;
    }

    // Resolves one widget point to the topmost matching preview layer
    bool PreviewWidget::interactionTargetAt(const QPoint& widgetPos,
                                            PreviewInteractionTarget& outTarget,
                                            const QString& sourceId,
                                            bool rawOnly) const
    {
        return resolveInteractionTarget(widgetPos, outTarget, sourceId, rawOnly, QString());
    }

    // Resolves all visible layers under one widget point
    QVector<PreviewWidget::PreviewInteractionTarget> PreviewWidget::interactionTargetsAt(
        const QPoint& widgetPos) const
    {
        QVector<PreviewInteractionTarget> targets;
        QMap<QString, FrameSourceState> frameSources;
        std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
        std::vector<RenderItem> renderItems;
        buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);

        for (const RenderItem& item : renderItems)
        {
            if (!item.area.contains(widgetPos))
            {
                continue;
            }
            if (item.display.blending != Blending::Opaque && item.display.opacityPercent <= 0)
            {
                continue;
            }

            const FrameSourceState& frameState = *item.info->frameState;
            QRect displayRect;
            QSize imageSize;
            if (!resolveDisplayGeometry(frameState,
                                        item.processed,
                                        item.layerKey,
                                        item.area,
                                        displayRect,
                                        imageSize)
                || !displayRect.contains(widgetPos))
            {
                continue;
            }

            QPoint imagePos;
            if (!mapWidgetPositionToImage(frameState,
                                          item.processed,
                                          item.layerKey,
                                          item.area,
                                          widgetPos,
                                          imagePos))
            {
                continue;
            }

            targets.append({item.layerKey,
                            item.info->sourceId,
                            imagePos,
                            item.area,
                            displayRect,
                            item.processed});
        }
        return targets;
    }

    // Initializes OpenGL state for preview rendering
    void PreviewWidget::initializeGL()
    {
        initializeOpenGLFunctions();
        m_gl3dFunctions.initializeOpenGLFunctions();

        const QSurfaceFormat format = context()->format();
        QString profile = QStringLiteral("No profile");
        if (format.profile() == QSurfaceFormat::CoreProfile)
        {
            profile = QStringLiteral("Core profile");
        }
        else if (format.profile() == QSurfaceFormat::CompatibilityProfile)
        {
            profile = QStringLiteral("Compatibility profile");
        }
        const auto glString = [this](GLenum name)
        {
            const GLubyte* value = glGetString(name);
            return value
                       ? QString::fromLatin1(reinterpret_cast<const char*>(value))
                       : QStringLiteral("Unavailable");
        };
        qInfo().noquote()
            << QStringLiteral("OpenGL context: %1 %2.%3, %4")
                   .arg(context()->isOpenGLES() ? QStringLiteral("OpenGL ES")
                                               : QStringLiteral("Desktop OpenGL"))
                   .arg(format.majorVersion())
                   .arg(format.minorVersion())
                   .arg(profile);
        qInfo().noquote() << QStringLiteral("OpenGL vendor: %1").arg(glString(GL_VENDOR));
        qInfo().noquote() << QStringLiteral("OpenGL renderer: %1").arg(glString(GL_RENDERER));
        qInfo().noquote() << QStringLiteral("OpenGL version: %1").arg(glString(GL_VERSION));
        qInfo().noquote() << QStringLiteral("GLSL version: %1").arg(glString(GL_SHADING_LANGUAGE_VERSION));

        glDisable(GL_DEPTH_TEST);
        ensureGlPipeline();
    }

    // Updates the OpenGL viewport after resize
    void PreviewWidget::resizeGL(int, int)
    {
        applyViewportForRect(rect());
        m_placeholderLabel->setGeometry(rect());
        updateSliceBarGeometry();
    }

    void PreviewWidget::updateSliceBar()
    {
        const int sliceCount = m_layerSliceCounts.value(m_activeLayerKey, 1);
        if (sliceCount <= 1)
        {
            m_sliceBar->hide();
            m_sliceTimer.stop();
            m_slicePlayButton->setChecked(false);
            return;
        }

        m_sliceSlider->setRange(0, sliceCount - 1);
        {
            const QSignalBlocker blocker(m_sliceSlider);
            m_sliceSlider->setValue(m_layerSliceIndices.value(m_activeLayerKey));
        }
        scopeone::core::StackShape shape;
        const bool known = activeStackShape(shape);
        const bool composite = known && shape.channels > 1 && m_layerComposite.value(m_activeLayerKey, false);
        {
            const QSignalBlocker blocker(m_compositeCheck);
            m_compositeCheck->setChecked(composite);
        }
        m_compositeCheck->setVisible(known && shape.channels > 1);
        // With the channels on top of each other they have no slider, and a stack of channels only has none
        if (composite && shape.axisCount() - 1 == 0)
        {
            m_sliceBar->show();
            m_sliceSlider->hide();
            m_sliceLabel->hide();
            for (int axis = 0; axis < 3; ++axis)
            {
                m_axisSliders[axis]->hide();
                m_axisLabels[axis]->hide();
            }
            updateSliceBarGeometry();
            return;
        }
        const bool axes = known && shape.isHyperstack();
        m_sliceSlider->setVisible(!axes);
        m_sliceLabel->setVisible(!axes);
        int rest = m_layerSliceIndices.value(m_activeLayerKey);
        int coordinates[3]{0, 0, 0};
        if (axes)
        {
            // Splits the slice number into positions on the axes, starting from the fastest one
            for (int i = shape.order.size() - 1; i >= 0; --i)
            {
                const QChar letter = shape.order.at(i);
                const int axis = letter == QLatin1Char('C') ? 0 : (letter == QLatin1Char('Z') ? 1 : 2);
                const int size = shape.axisSize(letter);
                coordinates[axis] = rest % size;
                rest /= size;
            }
        }
        for (int axis = 0; axis < 3; ++axis)
        {
            const QChar letter = QLatin1Char(axis == 0 ? 'C' : (axis == 1 ? 'Z' : 'T'));
            const int size = axes ? shape.axisSize(letter) : 1;
            const bool shown = axes && size > 1 && !(composite && letter == QLatin1Char('C'));
            m_axisSliders[axis]->setVisible(shown);
            m_axisLabels[axis]->setVisible(shown);
            if (shown)
            {
                const QSignalBlocker blocker(m_axisSliders[axis]);
                m_axisSliders[axis]->setRange(0, size - 1);
                m_axisSliders[axis]->setValue(coordinates[axis]);
                m_axisLabels[axis]->setText(tr("%1 %2/%3").arg(letter).arg(coordinates[axis] + 1).arg(size));
            }
        }
        updateSliceBarGeometry();
    }

    // The bar of the slices lies under the images and takes its room, so it never covers them
    void PreviewWidget::updateSliceBarGeometry()
    {
        const auto hideBar = [this]()
        {
            m_sliceBar->hide();
            if (m_sliceBarReserve != 0)
            {
                m_sliceBarReserve = 0;
                update();
            }
        };
        const int sliceCount = m_layerSliceCounts.value(m_activeLayerKey, 1);
        if (sliceCount <= 1 || width() < 80)
        {
            hideBar();
            return;
        }

        const int margin = 6;
        scopeone::core::StackShape barShape;
        const bool barKnown = activeStackShape(barShape);
        const bool barComposite = barKnown && barShape.channels > 1 && m_layerComposite.value(m_activeLayerKey, false);
        const int rows = barKnown && barShape.isHyperstack() ? std::max(1, barShape.axisCount() - (barComposite ? 1 : 0)) : 1;
        const int barHeight = 8 + rows * 20;
        const int barWidth = width() - 2 * margin;

        const bool compact = barWidth < 260;
        const bool ultraCompact = barWidth < 160;

        m_slicePlayButton->setVisible(!ultraCompact);
        m_sliceLabel->setText(sliceLabelText(m_sliceSlider->value() + 1, compact));

        const int reserve = barHeight + 2 * margin;
        if (m_sliceBarReserve != reserve)
        {
            m_sliceBarReserve = reserve;
            update();
        }
        m_sliceBar->setMaximumSize(barWidth, barHeight);
        m_sliceBar->setGeometry(margin, height() - barHeight - margin, barWidth, barHeight);
        m_sliceBar->show();
        m_sliceBar->raise();
    }

    // Computes tiled preview rectangles for visible layers
    std::vector<QRect> PreviewWidget::computeLayout(int count) const
    {
        std::vector<QRect> areas;
        if (count <= 0)
        {
            return areas;
        }

        const int w = width();
        const int h = std::max(40, height() - m_sliceBarReserve);

        if (count == 1)
        {
            areas.push_back(QRect(0, 0, w, h));
            return areas;
        }

        if (count == 2)
        {
            areas.push_back(QRect(0, 0, w / 2, h));
            areas.push_back(QRect(w / 2, 0, w - w / 2, h));
            return areas;
        }

        const int cellW = w / 2;
        const int cellH = h / 2;
        areas.push_back(QRect(0, 0, cellW, cellH));
        areas.push_back(QRect(cellW, 0, w - cellW, cellH));
        areas.push_back(QRect(0, cellH, cellW, h - cellH));
        areas.push_back(QRect(cellW, cellH, w - cellW, h - cellH));

        if (count < static_cast<int>(areas.size()))
        {
            areas.resize(static_cast<size_t>(count));
        }
        return areas;
    }

    // Builds the render items that will be drawn this frame
    std::vector<PreviewWidget::RenderItem> PreviewWidget::buildRenderItems(
        const std::vector<FrameSourceRenderInfo>& frameSourceRenderInfos) const
    {
        std::vector<RenderItem> items;
        if (frameSourceRenderInfos.empty())
        {
            return items;
        }

        const QRect full(0, 0, width(), height());
        QMap<QString, const FrameSourceRenderInfo*> renderInfoBySourceId;
        for (const auto& info : frameSourceRenderInfos)
        {
            renderInfoBySourceId.insert(info.sourceId, &info);
        }

        auto addItem = [&](const FrameSourceRenderInfo* info, bool processed, const QString& layerKey, const QRect& area)
        {
            const LayerDisplaySettings display = layerDisplaySettings(layerKey);
            const bool firstVisibleInArea = std::none_of(items.cbegin(), items.cend(),
                                                         [&area](const RenderItem& item)
                                                         {
                                                             return item.area == area;
                                                         });
            items.push_back({info, processed, layerKey, area, display, firstVisibleInArea});
        };

        std::vector<LayerRenderItem> layers;
        layers.reserve(frameSourceRenderInfos.size() * 2);

        for (const QString& layerKey : m_sceneModel->layerIds())
        {
            if (m_layerLayoutMode == LayerLayoutMode::SideBySide && layers.size() >= 4)
            {
                break;
            }
            if (!layerDisplaySettings(layerKey).visible)
            {
                continue;
            }

            const QString sourceId = ScopeOneCore::sourceIdFromLayerKey(layerKey);
            const auto it = renderInfoBySourceId.constFind(sourceId);
            if (it == renderInfoBySourceId.constEnd())
            {
                continue;
            }

            const FrameSourceRenderInfo* info = it.value();
            const bool processed = ScopeOneCore::isProcessedLayerKey(layerKey);
            if (processed && !info->hasProcessedFrame)
            {
                continue;
            }
            if (!processed && !info->hasRawFrame)
            {
                continue;
            }

            layers.push_back({info, processed, layerKey});
        }

        if (layers.empty())
        {
            return items;
        }

        if (m_layerLayoutMode == LayerLayoutMode::SideBySide)
        {
            const auto areas = computeLayout(static_cast<int>(layers.size()));
            const size_t limit = std::min<size_t>(layers.size(), areas.size());
            for (size_t i = 0; i < limit; ++i)
            {
                addItem(layers[i].info, layers[i].processed, layers[i].layerKey, areas[i]);
            }
            return items;
        }

        for (const LayerRenderItem& layer : layers)
        {
            addItem(layer.info, layer.processed, layer.layerKey, full);
        }
        return items;
    }

    // Draws the current preview frame with OpenGL
    void PreviewWidget::paintGL()
    {
        if (!context() || !context()->isValid())
        {
            return;
        }
        glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
        glDisable(GL_SCISSOR_TEST);
        applyViewportForRect(rect());
        glDepthMask(GL_TRUE);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        bool canGpu = m_glInited && m_prog.isLinked();
        QMap<QString, FrameSourceState> frameSources;
        std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
        std::vector<RenderItem> renderItems;
        buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);

        // Latency probe: at the end of this draw, write each frame drawn for the first time:
        // kind, time in ms, latency in ms from its nanosecond timestamp
        struct LatencyProbe
        {
            QOpenGLFunctions* gl;
            const QMap<QString, FrameSourceState>& sources;
            ~LatencyProbe()
            {
                static QMap<QString, quint64> lastRevision;
                QFile* const file = latencyProbeFile();
                if (!file)
                    return;
                gl->glFinish();
                const qint64 nowNs = latencyProbeNowNs();
                for (auto it = sources.cbegin(); it != sources.cend(); ++it)
                {
                    const bool processed = it->processedFrame.isValid();
                    const auto& frame = processed ? it->processedFrame : it->rawFrame;
                    const quint64 revision = processed ? it->processedRevision : it->rawRevision;
                    if (!frame.isValid() || frame.timestampNs == 0)
                        continue;
                    const QString key = it.key() + (processed ? QStringLiteral("/p") : QStringLiteral("/r"));
                    if (lastRevision.value(key) == revision)
                        continue;
                    lastRevision.insert(key, revision);
                    file->write(QStringLiteral("%1 %2 %3 %4 %5\n")
                                    .arg(processed ? QStringLiteral("processed") : QStringLiteral("raw"))
                                    .arg(nowNs / 1000000)
                                    .arg(static_cast<double>(nowNs - static_cast<qint64>(frame.timestampNs)) / 1e6, 0, 'f', 3)
                                    .arg(frame.frameIndex)
                                    .arg(frame.timestampNs)
                                    .toUtf8());
                }
            }
        } latencyProbe{context()->functions(), frameSources};

        for (const RenderItem& item : renderItems)
        {
            const quint64 revision = item.processed ? item.info->frameState->processedRevision
                                                    : item.info->frameState->rawRevision;
            quint64& drawn = m_drawnRevisions[item.layerKey];
            if (revision != drawn)
            {
                drawn = revision;
                ++m_drawnCounts[item.layerKey];
            }
        }

        if (frameSourceRenderInfos.empty())
        {
            showPlaceholder(m_placeholderText);
            return;
        }
        if (canGpu)
        {
            if (renderItems.empty())
            {
                showPlaceholder(m_placeholderText);
                return;
            }

            m_placeholderLabel->hide();
            // Each layer is drawn as an image or as a surface, as it was set
            std::vector<RenderItem> flatItems;
            std::vector<RenderItem> surfaceItems;
            for (const RenderItem& item : renderItems)
            {
                (layerDimensionMode(item.layerKey) == ViewDimensionMode::ThreeDimensional ? surfaceItems : flatItems)
                    .push_back(item);
            }
            if (!surfaceItems.empty() && !flatItems.empty())
            {
                glDisable(GL_DEPTH_TEST);
                for (const RenderItem& item : flatItems)
                {
                    drawRenderItem(item);
                }
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                drawSurfaceTiles(surfaceItems);

                QPainter p(this);
                p.setRenderHint(QPainter::Antialiasing, true);
                if (m_sceneModel->hasMarkups() || m_draft.dragging || m_draft.polygonActive)
                {
                    drawMarkups(p, flatItems);
                    drawActiveInteractionMarkup(p, flatItems);
                }
                if (m_scaleBarVisible)
                {
                    drawScaleBar(p, flatItems);
                }
                drawTileLabelsAndBadges(p, flatItems);
                drawLinkedCursor(p, flatItems);
                drawSurfaceTileLabels(p, surfaceItems, tr("3D: %1"));
                if (m_threeDimensionalColorbarVisible)
                {
                    const RenderItem& activeSurface = activeItemOr(surfaceItems, surfaceItems.front());
                    draw3dColorbar(p, activeSurface, activeSurface.area);
                }
                return;
            }
            if (flatItems.empty())
            {
                if (m_layerLayoutMode == LayerLayoutMode::SideBySide)
                {
                    drawSurfaceTiles(renderItems);

                    QPainter p(this);
                    p.setRenderHint(QPainter::Antialiasing, true);
                    drawSurfaceTileLabels(p, renderItems, QStringLiteral("%1"));
                    if (m_threeDimensionalColorbarVisible)
                    {
                        const RenderItem& activeItem = activeItemOr(renderItems, renderItems.front());
                        draw3dColorbar(p, activeItem, activeItem.area);
                    }
                    p.setPen(QColor(220, 225, 230, 190));
                    p.drawText(QRect(12, height() - 28, width() - 24, 18),
                               Qt::AlignRight | Qt::AlignVCenter,
                               tr("Left drag: orbit   Right drag: pan   Wheel: zoom"));
                    return;
                }

                const RenderItem* surfaceItem = &activeItemOr(renderItems, renderItems.back());

                glDisable(GL_SCISSOR_TEST);
                applyViewportForRect(rect());
                draw3dSurface(*surfaceItem,
                              cameraForLayer(surfaceItem->layerKey),
                              rect());

                QPainter p(this);
                p.setRenderHint(QPainter::Antialiasing, true);
                QFont font = p.font();
                font.setBold(true);
                p.setFont(font);
                const QString title = tr("3D Surface: %1").arg(layerName(surfaceItem->layerKey));
                const QString detail = tr("Z-Scale %1x%2").arg(m_zScale, 0, 'f', 2)
                    .arg(m_wireframe3d ? tr(" | Wireframe") : QString());
                const QRect panelRect(12, 12, 230, 52);
                p.setPen(Qt::NoPen);
                p.setBrush(QColor(0, 0, 0, 170));
                p.drawRoundedRect(panelRect, 5, 5);
                p.setPen(Qt::white);
                p.drawText(panelRect.adjusted(10, 7, -10, -26),
                           Qt::AlignLeft | Qt::AlignVCenter,
                           title);
                font.setBold(false);
                p.setFont(font);
                p.drawText(panelRect.adjusted(10, 25, -10, -7),
                           Qt::AlignLeft | Qt::AlignVCenter,
                           detail);
                if (m_threeDimensionalColorbarVisible)
                {
                    draw3dColorbar(p, *surfaceItem, rect());
                }
                p.setPen(QColor(220, 225, 230, 190));
                p.drawText(QRect(12, height() - 28, width() - 24, 18),
                           Qt::AlignRight | Qt::AlignVCenter,
                           tr("Left drag: orbit   Right drag: pan   Wheel: zoom"));
                return;
            }

            glDisable(GL_DEPTH_TEST);
            for (const auto& item : renderItems)
            {
                drawRenderItem(item);
            }

            glDisable(GL_SCISSOR_TEST);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            applyViewportForRect(rect());
            QPainter p(this);
            if (m_sceneModel->hasMarkups() || m_draft.dragging || m_draft.polygonActive)
            {
                drawMarkups(p, renderItems);
                drawActiveInteractionMarkup(p, renderItems);
            }
            if (m_scaleBarVisible)
            {
                drawScaleBar(p, renderItems);
            }
            drawTileLabelsAndBadges(p, renderItems);
            drawLinkedCursor(p, renderItems);
            return;
        }

        static bool warned = false;
        if (!warned)
        {
            qWarning() << "PreviewWidget: GPU rendering unavailable; CPU rendering is not enabled";
            warned = true;
        }
        showPlaceholder(QStringLiteral(
            "Preview unavailable\nOpenGL initialization failed on this system"));
        return;
    }

    // Creates shaders buffers and uniforms for preview rendering
    void PreviewWidget::ensureGlPipeline()
    {
        if (m_glInited) return;
        const QStringList colormaps = ImageSceneModel::supportedColormaps();
        const QByteArray atlas = buildColormapAtlas(colormaps);
        if (atlas.isEmpty())
        {
            return;
        }
        const float verts[] = {
            -1.f, -1.f, 0.f, 0.f,
            1.f, -1.f, 1.f, 0.f,
            -1.f, 1.f, 0.f, 1.f,
            1.f, 1.f, 1.f, 1.f,
        };
        m_vao.create();
        glGenBuffers(1, &m_vbo);
        m_vao.bind();
        glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);

        const char* vs = R"(
        #version 330 core
        layout (location = 0) in vec2 aPos;
        layout (location = 1) in vec2 aUV;
        out vec2 vUV;
        uniform vec2 uUvScale;
        uniform vec2 uUvOffset;
        void main(){ vUV = aUV * uUvScale + uUvOffset; gl_Position = vec4(aPos, 0.0, 1.0); }
    )";
        const char* fs = R"(
        #version 330 core
        in vec2 vUV; out vec4 FragColor;
        uniform sampler2D uTex;
        uniform float uMinNorm;
        uniform float uMaxNorm;
        uniform float uTexNormScale;
        uniform float uAlpha;
        uniform float uGamma;
        uniform int uColormap;
        uniform int uShowClipping;
        uniform sampler2D uColormapLut;
        vec3 applyColormap(float t, int map) {
            vec2 lutSize = vec2(textureSize(uColormapLut, 0));
            float column = (t * (lutSize.x - 1.0) + 0.5) / lutSize.x;
            float row = (float(map) + 0.5) / lutSize.y;
            return texture(uColormapLut, vec2(column, row)).rgb;
        }
        void main(){
            vec4 s = texture(uTex, vUV);
            float t0 = s.r * uTexNormScale;
            if (uShowClipping == 1) {
                if (t0 >= 0.999) {
                    FragColor = vec4(1.0, 0.0, 0.0, uAlpha);
                    return;
                }
                if (t0 <= 0.0001) {
                    FragColor = vec4(0.0, 0.2, 1.0, uAlpha);
                    return;
                }
            }
            float t = clamp((t0 - uMinNorm) / max(uMaxNorm - uMinNorm, 1e-6), 0.0, 1.0);
            t = pow(t, 1.0 / max(uGamma, 1e-3));
            FragColor = vec4(applyColormap(t, uColormap), uAlpha);
        }
    )";
        if (!m_prog.addShaderFromSourceCode(QOpenGLShader::Vertex, vs))
        {
            qCritical() << "PreviewWidget: vertex shader compile FAILED - GPU rendering disabled" << m_prog.log();
            update();
            return;
        }
        if (!m_prog.addShaderFromSourceCode(QOpenGLShader::Fragment, fs))
        {
            qCritical() << "PreviewWidget: fragment shader compile FAILED - GPU rendering disabled" << m_prog.log();
            update();
            return;
        }
        if (!m_prog.link())
        {
            qCritical() << "PreviewWidget: shader link FAILED - GPU rendering disabled" << m_prog.log();
            update();
            return;
        }
        m_prog.bind();
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
        m_uTex = m_prog.uniformLocation("uTex");
        m_uMinNorm = m_prog.uniformLocation("uMinNorm");
        m_uMaxNorm = m_prog.uniformLocation("uMaxNorm");
        m_uTexNormScale = m_prog.uniformLocation("uTexNormScale");
        m_uAlpha = m_prog.uniformLocation("uAlpha");
        m_uGamma = m_prog.uniformLocation("uGamma");
        m_uColormap = m_prog.uniformLocation("uColormap");
        m_uColormapLut = m_prog.uniformLocation("uColormapLut");
        m_uUvScale = m_prog.uniformLocation("uUvScale");
        m_uUvOffset = m_prog.uniformLocation("uUvOffset");
        m_uShowClipping = m_prog.uniformLocation("uShowClipping");

        const char* vs3d = R"(
        #version 330 core
        layout (location = 0) in vec2 aPos;
        layout (location = 1) in vec2 aUV;
        out vec2 vUV;
        out float vHeight;
        uniform sampler2D uTex;
        uniform mat4 uMvp;
        uniform float uMinNorm;
        uniform float uMaxNorm;
        uniform float uTexNormScale;
        uniform float uGamma;
        uniform float uZScale;
        uniform vec2 uUvScale;
        uniform vec2 uUvOffset;
        float heightAt(vec2 uv) {
            float value = texture(uTex, uv * uUvScale + uUvOffset).r * uTexNormScale;
            float normalized = clamp((value - uMinNorm) / max(uMaxNorm - uMinNorm, 1e-6), 0.0, 1.0);
            return pow(normalized, 1.0 / max(uGamma, 1e-3));
        }
        void main() {
            vUV = aUV * uUvScale + uUvOffset;
            vHeight = heightAt(aUV);
            gl_Position = uMvp * vec4(aPos, vHeight * uZScale, 1.0);
        }
        )";
        const char* fs3d = R"(
        #version 330 core
        in vec2 vUV;
        in float vHeight;
        out vec4 FragColor;
        uniform sampler2D uTex;
        uniform float uMinNorm;
        uniform float uMaxNorm;
        uniform float uTexNormScale;
        uniform float uGamma;
        uniform int uColormap;
        uniform int uShowClipping;
        uniform sampler2D uColormapLut;
        uniform vec3 uLightDirection;
        vec3 applyColormap(float t, int map) {
            vec2 lutSize = vec2(textureSize(uColormapLut, 0));
            float column = (t * (lutSize.x - 1.0) + 0.5) / lutSize.x;
            float row = (float(map) + 0.5) / lutSize.y;
            return texture(uColormapLut, vec2(column, row)).rgb;
        }
        void main() {
            float value = texture(uTex, vUV).r * uTexNormScale;
            if (uShowClipping == 1 && value >= 0.999) {
                FragColor = vec4(1.0, 0.0, 0.0, 1.0);
                return;
            }
            if (uShowClipping == 1 && value <= 0.0001) {
                FragColor = vec4(0.0, 0.2, 1.0, 1.0);
                return;
            }
            vec2 texel = 1.0 / vec2(textureSize(uTex, 0));
            float dx = texture(uTex, clamp(vUV + vec2(texel.x, 0.0), 0.0, 1.0)).r
                       - texture(uTex, clamp(vUV - vec2(texel.x, 0.0), 0.0, 1.0)).r;
            float dy = texture(uTex, clamp(vUV + vec2(0.0, texel.y), 0.0, 1.0)).r
                       - texture(uTex, clamp(vUV - vec2(0.0, texel.y), 0.0, 1.0)).r;
            vec3 normal = normalize(vec3(-dx * 4.0, -dy * 4.0, 1.0));
            float diffuse = max(dot(normal, normalize(uLightDirection)), 0.0);
            float lighting = 0.28 + 0.72 * diffuse;
            float normalized = clamp((value - uMinNorm) / max(uMaxNorm - uMinNorm, 1e-6), 0.0, 1.0);
            normalized = pow(normalized, 1.0 / max(uGamma, 1e-3));
            FragColor = vec4(applyColormap(normalized, uColormap) * lighting, 1.0);
        }
        )";
        if (!m_prog3d.addShaderFromSourceCode(QOpenGLShader::Vertex, vs3d)
            || !m_prog3d.addShaderFromSourceCode(QOpenGLShader::Fragment, fs3d)
            || !m_prog3d.link())
        {
            qCritical() << "PreviewWidget: 3D shader setup FAILED" << m_prog3d.log();
            return;
        }

        constexpr int gridSize = 256;
        std::vector<float> gridVertices;
        gridVertices.reserve(gridSize * gridSize * 4);
        for (int y = 0; y < gridSize; ++y)
        {
            const float v = static_cast<float>(y) / static_cast<float>(gridSize - 1);
            for (int x = 0; x < gridSize; ++x)
            {
                const float u = static_cast<float>(x) / static_cast<float>(gridSize - 1);
                gridVertices.push_back(u * 2.0f - 1.0f);
                gridVertices.push_back(v * 2.0f - 1.0f);
                gridVertices.push_back(u);
                gridVertices.push_back(1.0f - v);
            }
        }

        std::vector<GLuint> gridIndices;
        gridIndices.reserve((gridSize - 1) * (gridSize - 1) * 6);
        for (int y = 0; y < gridSize - 1; ++y)
        {
            for (int x = 0; x < gridSize - 1; ++x)
            {
                const GLuint topLeft = static_cast<GLuint>(y * gridSize + x);
                const GLuint topRight = topLeft + 1;
                const GLuint bottomLeft = static_cast<GLuint>((y + 1) * gridSize + x);
                const GLuint bottomRight = bottomLeft + 1;
                gridIndices.insert(gridIndices.end(),
                                   {topLeft, bottomLeft, topRight,
                                    topRight, bottomLeft, bottomRight});
            }
        }

        m_gridVao.create();
        glGenBuffers(1, &m_gridVbo);
        glGenBuffers(1, &m_gridIbo);
        m_gridVao.bind();
        glBindBuffer(GL_ARRAY_BUFFER, m_gridVbo);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(gridVertices.size() * sizeof(float)),
                     gridVertices.data(),
                     GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_gridIbo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(gridIndices.size() * sizeof(GLuint)),
                     gridIndices.data(),
                     GL_STATIC_DRAW);
        m_prog3d.bind();
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
        m_prog3d.release();
        m_gridVao.release();
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        m_gridElementCount = static_cast<int>(gridIndices.size());
        m_u3dTex = m_prog3d.uniformLocation("uTex");
        m_u3dMvp = m_prog3d.uniformLocation("uMvp");
        m_u3dMinNorm = m_prog3d.uniformLocation("uMinNorm");
        m_u3dMaxNorm = m_prog3d.uniformLocation("uMaxNorm");
        m_u3dTexNormScale = m_prog3d.uniformLocation("uTexNormScale");
        m_u3dZScale = m_prog3d.uniformLocation("uZScale");
        m_u3dGamma = m_prog3d.uniformLocation("uGamma");
        m_u3dColormap = m_prog3d.uniformLocation("uColormap");
        m_u3dColormapLut = m_prog3d.uniformLocation("uColormapLut");
        m_u3dShowClipping = m_prog3d.uniformLocation("uShowClipping");
        m_u3dUvScale = m_prog3d.uniformLocation("uUvScale");
        m_u3dUvOffset = m_prog3d.uniformLocation("uUvOffset");
        m_u3dLightDirection = m_prog3d.uniformLocation("uLightDirection");

        // Uploads all colormaps once for shader lookup
        glGenTextures(1, &m_colormapTexture);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, m_colormapTexture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8,
                     kColormapSize, colormaps.size(), 0,
                     GL_RGB, GL_UNSIGNED_BYTE, atlas.constData());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glActiveTexture(GL_TEXTURE0);
        m_prog.release();
        m_vao.release();
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        m_glInited = true;
    }

    // Sets texture coordinate transform for flips
    void PreviewWidget::setUvTransform(bool flipX, bool flipY)
    {
        const float sx = flipX ? -1.0f : 1.0f;
        const float sy = flipY ? 1.0f : -1.0f;
        const float ox = flipX ? 1.0f : 0.0f;
        const float oy = flipY ? 0.0f : 1.0f;

        if (m_uUvScale >= 0) m_prog.setUniformValue(m_uUvScale, sx, sy);
        if (m_uUvOffset >= 0) m_prog.setUniformValue(m_uUvOffset, ox, oy);
    }

    GLuint PreviewWidget::ensureFrameTexture(const QString& textureKey,
                                             const ImageFrame& frame,
                                             quint64 frameRevision)
    {
        GLenum uploadType = GL_UNSIGNED_BYTE;
        GLint internalFormat = GL_R8;
        int unpackAlign = 1;
        if (frame.isMono16())
        {
            uploadType = GL_UNSIGNED_SHORT;
            internalFormat = GL_R16;
            unpackAlign = 2;
        }

        const GLuint texId = getOrCreateTexture(textureKey,
                                                frame.width,
                                                frame.height,
                                                internalFormat);
        CachedTexture& cachedTexture = m_textureCache[textureKey];
        glBindTexture(GL_TEXTURE_2D, texId);
        if (cachedTexture.uploadedRevision == frameRevision)
        {
            return texId;
        }

        glPixelStorei(GL_UNPACK_ALIGNMENT, unpackAlign);
        const int bytesPerPixel = (uploadType == GL_UNSIGNED_SHORT) ? 2 : 1;
        const int rowPixels = frame.stride / bytesPerPixel;
        if (rowPixels != frame.width)
        {
            glPixelStorei(GL_UNPACK_ROW_LENGTH, rowPixels);
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                        frame.width, frame.height,
                        GL_RED, uploadType, frame.bytes.constData());
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        cachedTexture.uploadedRevision = frameRevision;
        return texId;
    }

    // Uploads and draws one image frame into a target rectangle
    void PreviewWidget::drawFrameInRect(const QString& textureKey,
                                        const ImageFrame& frame,
                                        quint64 frameRevision,
                                        const QRect& displayRect,
                                        const QRect& clipRect,
                                        bool flipX,
                                        bool flipY,
                                        const LayerDisplaySettings& display,
                                        bool firstVisibleInArea)
    {
        if (!frame.isValid() || displayRect.width() <= 0 || displayRect.height() <= 0) return;

        ensureGlPipeline();

        const GLint internalFormat = frame.isMono16() ? GL_R16 : GL_R8;
        const GLuint texId = ensureFrameTexture(textureKey, frame, frameRevision);

        m_prog.bind();
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texId);
        m_prog.setUniformValue(m_uTex, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, m_colormapTexture);
        m_prog.setUniformValue(m_uColormapLut, 1);
        glActiveTexture(GL_TEXTURE0);
        const int levelDomain = qMax(1, display.levelDomainMax);
        m_prog.setUniformValue(m_uMinNorm, static_cast<float>(display.levelMin) / static_cast<float>(levelDomain));
        m_prog.setUniformValue(m_uMaxNorm, static_cast<float>(display.levelMax) / static_cast<float>(levelDomain));
        const float bitMax = static_cast<float>(qMax(1, frame.maxValue()));
        const float sampleMax = (internalFormat == GL_R16) ? 65535.0f : 255.0f;
        const float texNormScale = sampleMax / bitMax;
        m_prog.setUniformValue(m_uTexNormScale, texNormScale);
        const float opacity = display.blending == Blending::Opaque
                                  ? 1.0f
                                  : qBound(0.0f, static_cast<float>(display.opacityPercent) / 100.0f, 1.0f);
        m_prog.setUniformValue(m_uAlpha, opacity);
        m_prog.setUniformValue(m_uGamma, static_cast<float>(std::clamp(display.gamma, 0.2, 2.0)));
        m_prog.setUniformValue(m_uColormap, display.colormapIndex);
        m_prog.setUniformValue(m_uShowClipping, m_clippingWarning ? 1 : 0);
        setUvTransform(flipX, flipY);

        if (display.blending == Blending::Opaque)
        {
            glDisable(GL_BLEND);
        }
        else
        {
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE);

            if (firstVisibleInArea)
            {
                if (display.blending == Blending::Minimum)
                {
                    glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, GL_ONE);
                }
                else if (display.blending == Blending::Additive)
                {
                    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ZERO, GL_ONE, GL_ONE);
                }
            }
            else if (display.blending == Blending::Additive)
            {
                glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_ONE, GL_ONE);
            }
            else if (display.blending == Blending::Minimum)
            {
                glBlendEquation(GL_MIN);
                glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE);
            }
            else if (display.blending == Blending::Multiplicative)
            {
                glBlendFuncSeparate(GL_DST_COLOR, GL_ZERO, GL_ONE, GL_ONE);
            }
        }

        glEnable(GL_SCISSOR_TEST);
        applyScissorForRect(clipRect);
        applyViewportForRect(displayRect);

        m_vao.bind();
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        m_vao.release();
        glBlendEquation(GL_FUNC_ADD);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        m_prog.release();
    }


    // Computes the target rectangle for an image inside an area
    QRect PreviewWidget::targetRectForImageSize(const QSize& imageSize,
                                                const FrameSourceState& frameState,
                                                const QString& layerKey,
                                                const QRect& avail) const
    {
        if (imageSize.width() <= 0 || imageSize.height() <= 0 || avail.width() <= 0 || avail.height() <= 0) return
            avail;

        const ViewportState viewport = viewportStateForLayer(layerKey);
        QSize s = imageSize;
        if (viewport.fitToWindow)
        {
            s.scale(avail.size(), Qt::KeepAspectRatio);
            s = s * (frameState.zoomPercent / 100.0);
        }
        else
        {
            const double z = (viewport.zoomPercent / 100.0) * (frameState.zoomPercent / 100.0);
            s = s * z;
        }

        int x = avail.x() + (avail.width() - s.width()) / 2 + frameState.offsetX;
        int y = avail.y() + (avail.height() - s.height()) / 2 + frameState.offsetY;
        if (!viewport.fitToWindow)
        {
            x += viewport.offset.x();
            y += viewport.offset.y();
        }
        return QRect(QPoint(x, y), s);
    }

    // Applies an OpenGL viewport for a logical widget rectangle
    void PreviewWidget::applyViewportForRect(const QRect& logicalRect)
    {
        if (logicalRect.width() <= 0 || logicalRect.height() <= 0)
        {
            return;
        }

        const QRect device = deviceRect(logicalRect);
        glViewport(device.x(), device.y(), device.width(), device.height());
    }

    // Applies an OpenGL scissor rectangle in logical widget coordinates
    void PreviewWidget::applyScissorForRect(const QRect& logicalRect)
    {
        const QRect clippedRect = logicalRect.intersected(rect());
        if (clippedRect.width() <= 0 || clippedRect.height() <= 0)
        {
            glScissor(0, 0, 0, 0);
            return;
        }

        const QRect device = deviceRect(clippedRect);
        glScissor(device.x(), device.y(), device.width(), device.height());
    }

    // A rectangle of the widget in device pixels, measured from the bottom as OpenGL does
    QRect PreviewWidget::deviceRect(const QRect& logicalRect) const
    {
        const qreal dpr = devicePixelRatioF();
        const int totalHeightPx = qMax(1, qRound(height() * dpr));
        const int xPx = qRound(logicalRect.x() * dpr);
        const int yPx = qRound(logicalRect.y() * dpr);
        const int wPx = qMax(1, qRound(logicalRect.width() * dpr));
        const int hPx = qMax(1, qRound(logicalRect.height() * dpr));
        return QRect(xPx, totalHeightPx - hPx - yPx, wPx, hPx);
    }

    // Returns an existing texture or creates one with matching shape
    GLuint PreviewWidget::getOrCreateTexture(const QString& key, int width, int height, GLenum internalFormat)
    {
        auto it = m_textureCache.find(key);
        if (it != m_textureCache.end())
        {
            CachedTexture& cached = it.value();
            if (cached.width == width && cached.height == height && cached.internalFormat == internalFormat)
            {
                return cached.texId;
            }
            glDeleteTextures(1, &cached.texId);
            m_textureCache.erase(it);
        }

        GLuint texId = 0;
        glGenTextures(1, &texId);
        glBindTexture(GL_TEXTURE_2D, texId);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        const GLenum uploadType = (internalFormat == GL_R16) ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;
        glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, width, height, 0, GL_RED, uploadType, nullptr);

        CachedTexture cached;
        cached.texId = texId;
        cached.width = width;
        cached.height = height;
        cached.internalFormat = internalFormat;
        m_textureCache[key] = cached;

        return texId;
    }

    // Deletes all cached OpenGL textures
    void PreviewWidget::cleanupTextureCache()
    {
        makeCurrent();
        for (auto it = m_textureCache.begin(); it != m_textureCache.end(); ++it)
        {
            glDeleteTextures(1, &it.value().texId);
        }
        m_textureCache.clear();
        if (m_colormapTexture != 0)
        {
            glDeleteTextures(1, &m_colormapTexture);
            m_colormapTexture = 0;
        }
        if (m_gridVbo != 0)
        {
            glDeleteBuffers(1, &m_gridVbo);
            m_gridVbo = 0;
        }
        if (m_gridIbo != 0)
        {
            glDeleteBuffers(1, &m_gridIbo);
            m_gridIbo = 0;
        }
        if (m_vbo != 0)
        {
            glDeleteBuffers(1, &m_vbo);
            m_vbo = 0;
        }
        m_gridVao.destroy();
        m_vao.destroy();
        doneCurrent();
    }

    // Starts a one-shot rectangle drag that sets the camera ROI
    void PreviewWidget::startROIDrawing(const QString& cameraId)
    {
        cancelDraft();
        m_draft.purpose = DraftPurpose::CameraRoi;
        m_draft.type = ImageSceneModel::MarkupType::Rect;
        m_draft.sourceId = cameraId;
        setFocus();
        setCursor(Qt::CrossCursor);
        update();
    }

    // Selects the shape tool used for new selections on the canvas
    void PreviewWidget::setAnalysisTool(AnalysisTool tool)
    {
        if (m_draft.purpose == DraftPurpose::Selection)
        {
            cancelDraft();
        }
        const bool changed = m_analysisTool != tool;
        m_analysisTool = tool;
        restoreToolCursor();
        if (changed)
        {
            emit analysisToolChanged(tool);
        }
    }

    // Shows the crosshair while a shape tool or a pending draft is active
    void PreviewWidget::restoreToolCursor()
    {
        if (m_analysisTool != AnalysisTool::Select || m_draft.purpose == DraftPurpose::CameraRoi)
        {
            setCursor(Qt::CrossCursor);
        }
        else
        {
            unsetCursor();
        }
    }

    // Drops the shape being drawn without creating anything
    void PreviewWidget::cancelDraft()
    {
        if (m_draft.purpose == DraftPurpose::None)
        {
            return;
        }
        m_draft = ShapeDraft{};
        restoreToolCursor();
        update();
    }

    // Converts the dragged widget shape to an image-space markup on its target layer
    bool PreviewWidget::draftImageMarkup(ImageSceneModel::Markup& outMarkup,
                                         FrameSourceState* outFrameState) const
    {
        if (m_draft.purpose == DraftPurpose::None || m_draft.layerKey.isEmpty())
        {
            return false;
        }
        FrameSourceState frameState;
        bool processed = false;
        QRect itemArea;
        QRect displayRect;
        QSize imageSize;
        if (!resolveLayerDisplayGeometry(m_draft.layerKey,
                                         frameState,
                                         processed,
                                         itemArea,
                                         displayRect,
                                         imageSize))
        {
            return false;
        }

        outMarkup = ImageSceneModel::Markup{};
        outMarkup.type = m_draft.type;
        outMarkup.role = m_draft.purpose == DraftPurpose::CameraRoi
                             ? ImageSceneModel::MarkupRole::Roi
                             : ImageSceneModel::MarkupRole::Generic;
        outMarkup.layerKey = m_draft.layerKey;
        outMarkup.sourceId = m_draft.sourceId;
        if (m_draft.type == ImageSceneModel::MarkupType::Polygon)
        {
            // Corners outside the image are moved onto its edge
            for (const QPoint& vertex : m_draft.vertices)
            {
                const QPoint inside(qBound(displayRect.left(), vertex.x(), displayRect.right()),
                                    qBound(displayRect.top(), vertex.y(), displayRect.bottom()));
                QPoint imagePoint;
                if (!mapWidgetPositionToImage(frameState, processed, m_draft.layerKey, itemArea,
                                              inside, imagePoint))
                {
                    return false;
                }
                outMarkup.points.append(imagePoint);
            }
        }
        else if (m_draft.type == ImageSceneModel::MarkupType::Line)
        {
            QPoint clippedStart;
            QPoint clippedEnd;
            if (!clipLineToRect(m_draft.start, m_draft.end, displayRect, clippedStart, clippedEnd)
                || !mapWidgetPositionToImage(frameState, processed, m_draft.layerKey, itemArea,
                                             clippedStart, outMarkup.start)
                || !mapWidgetPositionToImage(frameState, processed, m_draft.layerKey, itemArea,
                                             clippedEnd, outMarkup.end))
            {
                return false;
            }
        }
        else
        {
            const QRect clippedRect = QRect(m_draft.start, m_draft.end).normalized().intersected(displayRect);
            if (clippedRect.isEmpty()
                || !mapWidgetRectToImage(frameState, processed, m_draft.layerKey, itemArea,
                                         clippedRect, outMarkup.rect))
            {
                return false;
            }
        }
        if (outFrameState)
        {
            *outFrameState = frameState;
        }
        return true;
    }

    // Turns the released drag into a selection markup or a camera ROI request
    void PreviewWidget::finishDraft()
    {
        const QRect widgetRect = QRect(m_draft.start, m_draft.end).normalized();
        ImageSceneModel::Markup markup;
        FrameSourceState frameState;
        const bool mapped = draftImageMarkup(markup, &frameState);
        const ShapeDraft draft = m_draft;
        m_draft = ShapeDraft{};
        restoreToolCursor();
        update();
        if (!mapped)
        {
            return;
        }

        if (draft.purpose == DraftPurpose::CameraRoi)
        {
            if (widgetRect.width() < 10 || widgetRect.height() < 10
                || markup.rect.width() <= 0 || markup.rect.height() <= 0)
            {
                return;
            }
            const ImageFrame& rawFrame = frameState.rawFrame;
            emit roiDrawn(draft.sourceId,
                          markup.rect.x(),
                          markup.rect.y(),
                          markup.rect.width(),
                          markup.rect.height(),
                          rawFrame.hasSourceRoi() ? rawFrame.sourceRoiX : 0,
                          rawFrame.hasSourceRoi() ? rawFrame.sourceRoiY : 0);
            return;
        }

        QString markupId;
        if (draft.type == ImageSceneModel::MarkupType::Line)
        {
            // Core keeps the cross section line's profile live as new frames arrive
            markupId = m_sceneModel->createLine(draft.layerKey,
                                                markup.start,
                                                markup.end,
                                                QString(),
                                                ImageSceneModel::MarkupRole::CrossSection);
        }
        else if (widgetRect.width() >= 3 && widgetRect.height() >= 3)
        {
            markupId = draft.type == ImageSceneModel::MarkupType::Ellipse
                           ? m_sceneModel->createEllipse(draft.layerKey, markup.rect)
                           : m_sceneModel->createRect(draft.layerKey, markup.rect);
        }
        if (!markupId.isEmpty())
        {
            m_sceneModel->selectOnly(markupId);
        }
    }

    // Closes the polygon whose corners were clicked so far and makes it a selection
    void PreviewWidget::finishPolygonDraft()
    {
        ImageSceneModel::Markup markup;
        const bool mapped = draftImageMarkup(markup);
        const ShapeDraft draft = m_draft;
        m_draft = ShapeDraft{};
        restoreToolCursor();
        update();
        if (!mapped)
        {
            return;
        }
        // Corners that landed on the same pixel count once
        QList<QPoint> corners;
        for (const QPoint& point : markup.points)
        {
            if (corners.isEmpty() || corners.last() != point)
            {
                corners.append(point);
            }
        }
        if (corners.size() > 1 && corners.first() == corners.last())
        {
            corners.removeLast();
        }
        // A freehand path has a corner for every few pixels of the way, which are too many to keep
        if (draft.dragging)
        {
            corners = core::imageops::simplifiedOutline(corners, 0.8);
        }
        if (corners.size() < 3)
        {
            return;
        }
        const QString markupId = m_sceneModel->createPolygon(draft.layerKey, corners);
        if (!markupId.isEmpty())
        {
            m_sceneModel->selectOnly(markupId);
        }
    }

    // Starts active drawing interactions from a mouse press
    void PreviewWidget::contextMenuEvent(QContextMenuEvent* event)
    {
        // A right drag turns the 3D view, so it does not open a menu there
        if (modeAt(event->pos()) == ViewDimensionMode::ThreeDimensional)
        {
            return;
        }
        emit contextMenuRequested(event->globalPos());
    }

    void PreviewWidget::mousePressEvent(QMouseEvent* event)
    {
        emit activated();
        emit mousePositionChanged(event->pos());
        if (modeAt(event->pos()) == ViewDimensionMode::ThreeDimensional)
        {
            const QString layerKey = layerKeyAt3dPosition(event->pos());
            if (layerKey.isEmpty())
            {
                event->accept();
                return;
            }
            activateLayer(layerKey);
            m_surfaceLayerKey = layerKey;
            Camera3dState& camera = cameraForLayer(layerKey);
            if (event->button() == Qt::LeftButton)
            {
                m_surfaceOrbiting = true;
                m_surfacePanning = false;
                m_surfaceDragStart = event->pos();
                m_surfaceStartPitch = camera.pitch;
                m_surfaceStartYaw = camera.yaw;
                setCursor(Qt::ClosedHandCursor);
                event->accept();
                return;
            }
            if (event->button() == Qt::RightButton)
            {
                m_surfacePanning = true;
                m_surfaceOrbiting = false;
                m_surfaceDragStart = event->pos();
                m_surfaceStartPan = camera.pan;
                setCursor(Qt::SizeAllCursor);
                event->accept();
                return;
            }
        }
        if (event->button() == Qt::MiddleButton)
        {
            PreviewInteractionTarget target;
            if (!interactionTargetAt(event->pos(), target))
            {
                return;
            }

            setActiveLayerKey(target.layerKey);
            emit layerClicked(target.layerKey);
            ViewportState& viewport = viewportStateForLayer(target.layerKey);
            if (viewport.fitToWindow)
            {
                viewport.fitToWindow = false;
                keepImagePointAt(target, event->pos(), relativePosition(event->pos(), target.displayRect));
                emit fitToWindowChanged(false);
            }
            m_viewPanning = true;
            m_panLayerKey = target.layerKey;
            m_panStartWidgetPos = event->pos();
            m_panStartOffset = viewport.offset;
            setCursor(Qt::ClosedHandCursor);
            update();
            event->accept();
            return;
        }
        if (m_draft.purpose == DraftPurpose::CameraRoi && event->button() == Qt::LeftButton)
        {
            PreviewInteractionTarget target;
            if (!interactionTargetAt(event->pos(), target, m_draft.sourceId, true)
                || m_staticSourceIds.contains(target.sourceId))
            {
                return;
            }
            m_draft.sourceId = target.sourceId;
            m_draft.layerKey = target.layerKey;
            m_draft.start = event->pos();
            m_draft.end = event->pos();
            m_draft.dragging = true;
            update();
            return;
        }

        // A polygon takes the clicks that follow its first corner. A click on the first corner closes it.
        if (m_draft.polygonActive && event->button() == Qt::LeftButton)
        {
            PreviewInteractionTarget target;
            if (m_draft.vertices.size() >= 3
                && QLineF(QPointF(event->pos()), QPointF(m_draft.vertices.first())).length() <= 8.0)
            {
                finishPolygonDraft();
            }
            else if (interactionTargetAt(event->pos(), target) && target.layerKey == m_draft.layerKey)
            {
                m_draft.vertices.append(event->pos());
                m_draft.end = event->pos();
                update();
            }
            event->accept();
            return;
        }

        if (event->button() == Qt::LeftButton)
        {
            ImageSceneModel::Markup markup;
            PreviewInteractionTarget target;
            MarkupEditMode editMode = MarkupEditMode::None;
            int vertexIndex = -1;
            if (markupAtWidgetPosition(event->pos(), markup, target, editMode, &vertexIndex))
            {
                m_sceneModel->selectOnly(markup.id);
                m_dragMarkupId = markup.id;
                m_dragMarkupOriginal = markup;
                m_dragMarkupStartImagePos = target.imagePos;
                m_dragMarkupEditMode = editMode;
                m_dragMarkupVertex = vertexIndex;
                m_markupDragging = true;
                update();
                return;
            }
            m_sceneModel->selectOnly(QString());

            if (interactionTargetAt(event->pos(), target) && !target.layerKey.isEmpty())
            {
                setActiveLayerKey(target.layerKey);
                emit layerClicked(target.layerKey);
                if (m_analysisTool == AnalysisTool::Wand)
                {
                    // The region around the click that has a similar value
                    FrameSourceState wandState;
                    bool wandProcessed = false;
                    QRect wandArea;
                    QRect wandDisplay;
                    QSize wandSize;
                    if (resolveLayerDisplayGeometry(target.layerKey, wandState, wandProcessed, wandArea,
                                                    wandDisplay, wandSize))
                    {
                        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
                        const QList<QPoint> outline = core::imageops::wandOutline(
                            wandProcessed ? wandState.processedFrame : wandState.rawFrame,
                            target.imagePos,
                            settings.value(QStringLiteral("Wand/tolerance"), 0).toInt());
                        if (outline.size() >= 3)
                        {
                            const QString wandId = m_sceneModel->createPolygon(target.layerKey, outline);
                            if (!wandId.isEmpty())
                            {
                                m_sceneModel->selectOnly(wandId);
                            }
                        }
                    }
                    update();
                    return;
                }
                if (m_analysisTool == AnalysisTool::Point)
                {
                    // A point is placed by one click
                    const QString markupId = m_sceneModel->createPoint(target.layerKey, target.imagePos);
                    if (!markupId.isEmpty())
                    {
                        m_sceneModel->selectOnly(markupId);
                    }
                    update();
                    return;
                }
                if (m_analysisTool != AnalysisTool::Select)
                {
                    m_draft.purpose = DraftPurpose::Selection;
                    switch (m_analysisTool)
                    {
                    case AnalysisTool::Line:
                        m_draft.type = ImageSceneModel::MarkupType::Line;
                        break;
                    case AnalysisTool::Ellipse:
                        m_draft.type = ImageSceneModel::MarkupType::Ellipse;
                        break;
                    case AnalysisTool::Polygon:
                    case AnalysisTool::Freehand:
                        m_draft.type = ImageSceneModel::MarkupType::Polygon;
                        break;
                    default:
                        m_draft.type = ImageSceneModel::MarkupType::Rect;
                        break;
                    }
                    m_draft.sourceId = target.sourceId;
                    m_draft.layerKey = target.layerKey;
                    m_draft.start = event->pos();
                    m_draft.end = event->pos();
                    if (m_analysisTool == AnalysisTool::Polygon)
                    {
                        m_draft.polygonActive = true;
                        m_draft.vertices = {event->pos()};
                        setFocus();
                    }
                    else
                    {
                        m_draft.dragging = true;
                        if (m_analysisTool == AnalysisTool::Freehand)
                        {
                            m_draft.vertices = {event->pos()};
                        }
                    }
                    update();
                    return;
                }
            }
            else if (m_layerLayoutMode == LayerLayoutMode::SideBySide)
            {
                QMap<QString, FrameSourceState> frameSources;
                std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
                std::vector<RenderItem> renderItems;
                buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);
                for (const RenderItem& item : renderItems)
                {
                    if (item.area.contains(event->pos()))
                    {
                        setActiveLayerKey(item.layerKey);
                        emit layerClicked(item.layerKey);
                        break;
                    }
                }
            }
        }

        QOpenGLWidget::mousePressEvent(event);
    }

    // Toggles visibility of the layer under the double click
    void PreviewWidget::mouseDoubleClickEvent(QMouseEvent* event)
    {
        if (modeAt(event->pos()) == ViewDimensionMode::ThreeDimensional
            && event->button() == Qt::LeftButton)
        {
            const QString layerKey = layerKeyAt3dPosition(event->pos());
            if (!layerKey.isEmpty())
            {
                activateLayer(layerKey);
                reset3dCamera();
            }
            event->accept();
            return;
        }
        // The double click that ends a polygon must not also hide the other layers
        if (m_draft.polygonActive && event->button() == Qt::LeftButton)
        {
            finishPolygonDraft();
            event->accept();
            return;
        }
        if (event->button() == Qt::LeftButton)
        {
            PreviewInteractionTarget target;
            if (interactionTargetAt(event->pos(), target) && !target.layerKey.isEmpty())
            {
                if (m_savedVisibleLayerKeys.isEmpty())
                {
                    m_savedVisibleLayerKeys = m_sceneModel->visibleLayerIds();
                    m_sceneModel->setVisibleLayers({target.layerKey});
                }
                else
                {
                    m_sceneModel->setVisibleLayers(m_savedVisibleLayerKeys);
                    m_savedVisibleLayerKeys.clear();
                }
                update();
                return;
            }
            if (!m_savedVisibleLayerKeys.isEmpty())
            {
                m_sceneModel->setVisibleLayers(m_savedVisibleLayerKeys);
                m_savedVisibleLayerKeys.clear();
                update();
                return;
            }
        }
        QOpenGLWidget::mouseDoubleClickEvent(event);
    }

    // Updates active drawing interactions during mouse move
    void PreviewWidget::mouseMoveEvent(QMouseEvent* event)
    {
        emit mousePositionChanged(event->pos());
        update();
        if (m_surfaceOrbiting || m_surfacePanning || modeAt(event->pos()) == ViewDimensionMode::ThreeDimensional)
        {
            if (m_surfaceOrbiting)
            {
                Camera3dState& camera = cameraForLayer(m_surfaceLayerKey);
                const QPoint delta = event->pos() - m_surfaceDragStart;
                camera.yaw = m_surfaceStartYaw + static_cast<float>(delta.x()) * 0.5f;
                camera.pitch = qBound(-85.0f,
                                      m_surfaceStartPitch + static_cast<float>(delta.y()) * 0.5f,
                                      85.0f);
                update();
                return;
            }
            if (m_surfacePanning)
            {
                Camera3dState& camera = cameraForLayer(m_surfaceLayerKey);
                const QPoint delta = event->pos() - m_surfaceDragStart;
                QMap<QString, FrameSourceState> frameSources;
                std::vector<FrameSourceRenderInfo> frameSourceRenderInfos;
                std::vector<RenderItem> renderItems;
                buildRenderSnapshot(frameSources, frameSourceRenderInfos, renderItems);
                QRect area = rect();
                for (const RenderItem& item : renderItems)
                {
                    if (item.layerKey == m_surfaceLayerKey)
                    {
                        area = item.area;
                        break;
                    }
                }
                camera.pan = m_surfaceStartPan
                    + QVector2D(static_cast<float>(delta.x()) / static_cast<float>(area.width()),
                                -static_cast<float>(delta.y()) / static_cast<float>(area.height()));
                update();
                return;
            }
        }
        if (m_draft.dragging)
        {
            m_draft.end = event->pos();
            // A freehand outline collects the points that the pointer passes
            if (m_draft.type == ImageSceneModel::MarkupType::Polygon
                && (m_draft.vertices.isEmpty()
                    || (event->pos() - m_draft.vertices.last()).manhattanLength() >= 3))
            {
                m_draft.vertices.append(event->pos());
            }
            update();
            return;
        }
        if (m_draft.polygonActive && !m_viewPanning)
        {
            m_draft.end = event->pos();
            update();
            return;
        }

        if (m_viewPanning)
        {
            ViewportState& viewport = viewportStateForLayer(m_panLayerKey);
            viewport.offset = m_panStartOffset + event->pos() - m_panStartWidgetPos;
            emit mousePositionChanged(event->pos());
            update();
            return;
        }

        if (m_markupDragging)
        {
            FrameSourceState frameState;
            bool processed = false;
            QRect itemArea;
            QRect displayRect;
            QSize imageSize;
            QPoint imagePos;
            if (resolveLayerDisplayGeometry(m_dragMarkupOriginal.layerKey,
                                            frameState,
                                            processed,
                                            itemArea,
                                            displayRect,
                                            imageSize)
                && mapWidgetPositionToImage(frameState,
                                             processed,
                                             m_dragMarkupOriginal.layerKey,
                                             itemArea,
                                             event->pos(),
                                             imagePos))
            {
                if (m_dragMarkupOriginal.type == ImageSceneModel::MarkupType::Line)
                {
                    QPoint start = m_dragMarkupOriginal.start;
                    QPoint end = m_dragMarkupOriginal.end;
                    if (m_dragMarkupEditMode == MarkupEditMode::LineStart)
                    {
                        start = imagePos;
                    }
                    else if (m_dragMarkupEditMode == MarkupEditMode::LineEnd)
                    {
                        end = imagePos;
                    }
                    else
                    {
                        const QPoint delta = imagePos - m_dragMarkupStartImagePos;
                        start += delta;
                        end += delta;
                    }
                    m_sceneModel->updateLine(m_dragMarkupId, start, end);
                }
                else if (m_dragMarkupOriginal.type == ImageSceneModel::MarkupType::Point)
                {
                    m_sceneModel->updatePoint(m_dragMarkupId, imagePos);
                }
                else if (m_dragMarkupOriginal.type == ImageSceneModel::MarkupType::Polygon)
                {
                    QList<QPoint> corners = m_dragMarkupOriginal.points;
                    if (m_dragMarkupEditMode == MarkupEditMode::PolygonVertex
                        && m_dragMarkupVertex >= 0 && m_dragMarkupVertex < corners.size())
                    {
                        corners[m_dragMarkupVertex] = imagePos;
                    }
                    else
                    {
                        const QPoint delta = imagePos - m_dragMarkupStartImagePos;
                        for (QPoint& corner : corners)
                        {
                            corner += delta;
                        }
                    }
                    m_sceneModel->updatePolygon(m_dragMarkupId, corners);
                }
                else if (m_dragMarkupOriginal.type == ImageSceneModel::MarkupType::Rect
                         || m_dragMarkupOriginal.type == ImageSceneModel::MarkupType::Ellipse)
                {
                    const QRect originalRect = m_dragMarkupOriginal.rect.normalized();
                    if (m_dragMarkupEditMode == MarkupEditMode::RectTopLeft)
                    {
                        m_sceneModel->updateRect(m_dragMarkupId,
                                                  QRect(imagePos, originalRect.bottomRight()).normalized());
                    }
                    else if (m_dragMarkupEditMode == MarkupEditMode::RectTopRight)
                    {
                        m_sceneModel->updateRect(m_dragMarkupId,
                                                  QRect(QPoint(originalRect.left(), imagePos.y()),
                                                        QPoint(imagePos.x(), originalRect.bottom())).normalized());
                    }
                    else if (m_dragMarkupEditMode == MarkupEditMode::RectBottomLeft)
                    {
                        m_sceneModel->updateRect(m_dragMarkupId,
                                                  QRect(QPoint(imagePos.x(), originalRect.top()),
                                                        QPoint(originalRect.right(), imagePos.y())).normalized());
                    }
                    else if (m_dragMarkupEditMode == MarkupEditMode::RectBottomRight)
                    {
                        m_sceneModel->updateRect(m_dragMarkupId,
                                                  QRect(originalRect.topLeft(), imagePos).normalized());
                    }
                    else
                    {
                        const QPoint delta = imagePos - m_dragMarkupStartImagePos;
                        m_sceneModel->updateRect(m_dragMarkupId,
                                                  originalRect.translated(delta));
                    }
                }
            }
            update();
            return;
        }

        QOpenGLWidget::mouseMoveEvent(event);
    }

    // Finishes active drawing interactions in image coordinates
    void PreviewWidget::mouseReleaseEvent(QMouseEvent* event)
    {
        emit mousePositionChanged(event->pos());
        if (m_surfaceOrbiting || m_surfacePanning || modeAt(event->pos()) == ViewDimensionMode::ThreeDimensional)
        {
            if (m_surfaceOrbiting && event->button() == Qt::LeftButton)
            {
                m_surfaceOrbiting = false;
                m_surfaceLayerKey.clear();
                restoreToolCursor();
                event->accept();
                return;
            }
            if (m_surfacePanning && event->button() == Qt::RightButton)
            {
                m_surfacePanning = false;
                m_surfaceLayerKey.clear();
                restoreToolCursor();
                event->accept();
                return;
            }
        }
        if (m_viewPanning && event->button() == Qt::MiddleButton)
        {
            m_viewPanning = false;
            m_panLayerKey.clear();
            restoreToolCursor();
            update();
            event->accept();
            return;
        }
        if (m_draft.dragging && event->button() == Qt::LeftButton)
        {
            m_draft.end = event->pos();
            if (m_draft.type == ImageSceneModel::MarkupType::Polygon)
            {
                finishPolygonDraft();
            }
            else
            {
                finishDraft();
            }
            return;
        }

        if (m_markupDragging && event->button() == Qt::LeftButton)
        {
            m_markupDragging = false;
            m_dragMarkupId.clear();
            m_dragMarkupEditMode = MarkupEditMode::None;
            m_dragMarkupVertex = -1;
            update();
            return;
        }

        QOpenGLWidget::mouseReleaseEvent(event);
    }

    // Clears the cursor readout after the pointer leaves the preview
    void PreviewWidget::leaveEvent(QEvent* event)
    {
        emit mousePositionChanged(QPoint(-1, -1));
        update();
        QOpenGLWidget::leaveEvent(event);
    }

    // Handles control wheel zoom around the cursor anchor
    void PreviewWidget::wheelEvent(QWheelEvent* event)
    {
        if (modeAt(event->position().toPoint()) == ViewDimensionMode::ThreeDimensional)
        {
            const QPoint widgetPos = event->position().toPoint();
            const QString layerKey = layerKeyAt3dPosition(widgetPos);
            if (layerKey.isEmpty())
            {
                event->accept();
                return;
            }
            activateLayer(layerKey);
            Camera3dState& camera = cameraForLayer(layerKey);
            const int deltaY = event->angleDelta().y();
            if (deltaY != 0)
            {
                const int steps = wheelSteps(deltaY);
                camera.distance = qBound(0.8f,
                                          camera.distance * std::pow(0.88f,
                                                                      static_cast<float>(steps)),
                                          20.0f);
            }
            update();
            event->accept();
            return;
        }
        if (!(event->modifiers() & Qt::ControlModifier))
        {
            QOpenGLWidget::wheelEvent(event);
            return;
        }

        const int deltaY = event->angleDelta().y();
        if (deltaY == 0)
        {
            event->accept();
            return;
        }

        PreviewInteractionTarget target;
        const QPoint widgetPos = event->position().toPoint();
        if (!interactionTargetAt(widgetPos, target))
        {
            event->accept();
            return;
        }

        activateLayer(target.layerKey);

        const int steps = wheelSteps(deltaY);
        const QPointF relativePos = relativePosition(widgetPos, target.displayRect);
        ViewportState& viewport = viewportStateForLayer(target.layerKey);
        const bool wasFitToWindow = viewport.fitToWindow;
        viewport.fitToWindow = false;
        viewport.zoomPercent = qBound(10, viewport.zoomPercent + steps * 10, 800);

        if (wasFitToWindow)
        {
            emit fitToWindowChanged(false);
        }
        emit zoomLevelChanged(viewport.zoomPercent);
        keepImagePointAt(target, widgetPos, relativePos);
        update();
        event->accept();
    }

    // Makes a layer the active one, as a click on it does
    void PreviewWidget::activateLayer(const QString& layerKey)
    {
        if (m_activeLayerKey != layerKey)
        {
            setActiveLayerKey(layerKey);
            emit layerClicked(layerKey);
        }
    }

    // Wheel notches in a wheel delta, at least one for any movement
    int PreviewWidget::wheelSteps(int deltaY)
    {
        return deltaY / 120 != 0 ? deltaY / 120 : (deltaY > 0 ? 1 : -1);
    }

    // Where a point lies in a rectangle, from 0 to 1 along each side
    QPointF PreviewWidget::relativePosition(const QPoint& widgetPos, const QRect& rect)
    {
        return QPointF(static_cast<double>(widgetPos.x() - rect.x()) / static_cast<double>(rect.width()),
                       static_cast<double>(widgetPos.y() - rect.y()) / static_cast<double>(rect.height()));
    }

    // Moves the view of a layer after its zoom changed, so the image point that was at the
    // relative position of its old display rectangle is under the widget position again
    void PreviewWidget::keepImagePointAt(const PreviewInteractionTarget& target,
                                         const QPoint& widgetPos,
                                         const QPointF& relativePos)
    {
        const FrameSourceState frameState = snapshotFrameSources().value(target.sourceId);
        QRect newRect;
        QSize imageSize;
        if (resolveDisplayGeometry(frameState,
                                   target.processed,
                                   target.layerKey,
                                   target.itemArea,
                                   newRect,
                                   imageSize))
        {
            const int desiredX = qRound(widgetPos.x() - relativePos.x() * newRect.width());
            const int desiredY = qRound(widgetPos.y() - relativePos.y() * newRect.height());
            viewportStateForLayer(target.layerKey).offset += QPoint(desiredX - newRect.x(), desiredY - newRect.y());
        }
    }

    // Cancels active drawing modes from keyboard input
    void PreviewWidget::keyPressEvent(QKeyEvent* event)
    {
        if (layerDimensionMode(m_activeLayerKey) == ViewDimensionMode::ThreeDimensional
            && event->key() == Qt::Key_R)
        {
            reset3dCamera();
            event->accept();
            return;
        }
        if (m_draft.purpose != DraftPurpose::None && event->key() == Qt::Key_Escape)
        {
            cancelDraft();
            event->accept();
            return;
        }
        if (m_draft.polygonActive)
        {
            if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)
            {
                finishPolygonDraft();
                event->accept();
                return;
            }
            if (event->key() == Qt::Key_Backspace)
            {
                // Takes back the last corner, and the whole polygon when it was the only one
                m_draft.vertices.removeLast();
                if (m_draft.vertices.isEmpty())
                {
                    cancelDraft();
                }
                update();
                event->accept();
                return;
            }
        }

        if (event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace)
        {
            clearSelectedMarkups();
            event->accept();
            return;
        }

        if (event->key() == Qt::Key_Escape)
        {
            m_sceneModel->selectOnly(QString());
            event->accept();
            return;
        }

        // , and . step through time, < and > through Z, and Ctrl with , and . through the channels
        if (event->key() == Qt::Key_Comma || event->key() == Qt::Key_Period
            || event->key() == Qt::Key_Less || event->key() == Qt::Key_Greater)
        {
            const bool forward = event->key() == Qt::Key_Period || event->key() == Qt::Key_Greater;
            const QChar axis = (event->modifiers() & Qt::ControlModifier)
                                   ? QLatin1Char('C')
                                   : ((event->key() == Qt::Key_Less || event->key() == Qt::Key_Greater) ? QLatin1Char('Z')
                                                                                                         : QLatin1Char('T'));
            stepSlice(axis, forward ? 1 : -1);
            event->accept();
            return;
        }

        const bool bigStep = (event->modifiers() & Qt::ShiftModifier);
        if (event->key() == Qt::Key_Up)
        {
            emit stageStepRequested(0.0, 1.0, bigStep);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Down)
        {
            emit stageStepRequested(0.0, -1.0, bigStep);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Left)
        {
            emit stageStepRequested(-1.0, 0.0, bigStep);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Right)
        {
            emit stageStepRequested(1.0, 0.0, bigStep);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_PageUp)
        {
            emit stageZStepRequested(1.0, bigStep);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_PageDown)
        {
            emit stageZStepRequested(-1.0, bigStep);
            event->accept();
            return;
        }

        QOpenGLWidget::keyPressEvent(event);
    }

    // Accept file drag operations containing image files
    void PreviewWidget::dragEnterEvent(QDragEnterEvent* event)
    {
        if (event->mimeData()->hasUrls())
        {
            event->acceptProposedAction();
        }
    }

    // Process dropped files and emit image paths
    void PreviewWidget::dropEvent(QDropEvent* event)
    {
        const QList<QUrl> urls = event->mimeData()->urls();
        QStringList filePaths;
        for (const QUrl& url : urls)
        {
            if (url.isLocalFile())
            {
                filePaths.append(url.toLocalFile());
            }
        }
        if (!filePaths.isEmpty())
        {
            emit imageFilesDropped(filePaths);
            event->acceptProposedAction();
        }
    }
} // namespace scopeone::ui
