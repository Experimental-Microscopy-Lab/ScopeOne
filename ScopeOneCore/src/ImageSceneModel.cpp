#include "scopeone/ImageSceneModel.h"

#include <algorithm>
#include <QtGlobal>
#include <utility>

namespace scopeone::core
{
    namespace
    {
        bool transformsEqual(const scopeone::core::ImageTransform2D& left,
                             const scopeone::core::ImageTransform2D& right)
        {
            return qFuzzyCompare(left.m11, right.m11)
                && qFuzzyCompare(left.m12, right.m12)
                && qFuzzyCompare(left.m21, right.m21)
                && qFuzzyCompare(left.m22, right.m22)
                && qFuzzyCompare(left.dx, right.dx)
                && qFuzzyCompare(left.dy, right.dy);
        }

        bool displaysEqual(const scopeone::core::LayerDisplayState& left,
                           const scopeone::core::LayerDisplayState& right)
        {
            return left.visible == right.visible
                && left.opacityPercent == right.opacityPercent
                && qFuzzyCompare(left.gamma, right.gamma)
                && left.colormap == right.colormap
                && left.blending == right.blending
                && left.levelMin == right.levelMin
                && left.levelMax == right.levelMax
                && left.levelDomainMax == right.levelDomainMax;
        }

        QString canonicalName(const QString& value, const QStringList& supportedValues)
        {
            const QString trimmedValue = value.trimmed();
            for (const QString& supportedValue : supportedValues)
            {
                if (supportedValue.compare(trimmedValue, Qt::CaseInsensitive) == 0)
                {
                    return supportedValue;
                }
            }
            return {};
        }

        bool sourceTransformsEqual(const ImageSceneModel::SourceDisplayTransform& left,
                                   const ImageSceneModel::SourceDisplayTransform& right)
        {
            return left.offsetX == right.offsetX
                && left.offsetY == right.offsetY
                && left.flipX == right.flipX
                && left.flipY == right.flipY
                && left.zoomPercent == right.zoomPercent;
        }

        // The smallest rectangle that holds all corners, which hit tests and clipping use
        QRect polygonBounds(const QList<QPoint>& points)
        {
            QRect bounds(points.first(), QSize(1, 1));
            for (const QPoint& point : points)
            {
                bounds = bounds.united(QRect(point, QSize(1, 1)));
            }
            return bounds;
        }

        // Removes every markup the predicate selects and tells whether any was removed
        template <class Predicate>
        bool removeMarkupsIf(QList<scopeone::core::DocumentMarkup>& markups, Predicate&& selected)
        {
            const qsizetype before = markups.size();
            markups.removeIf(std::forward<Predicate>(selected));
            return markups.size() != before;
        }

        ImageSceneModel::Markup newMarkup(ImageSceneModel::MarkupType type,
                                          ImageSceneModel::MarkupRole role,
                                          const QString& layerKey,
                                          const QString& label)
        {
            ImageSceneModel::Markup markup;
            markup.type = type;
            markup.role = role;
            markup.layerKey = layerKey.trimmed();
            markup.label = label.trimmed();
            return markup;
        }

        ImageSceneModel::Markup markupFromDocument(
            const scopeone::core::DocumentMarkup& documentMarkup,
            const ImageSceneModel& sceneModel)
        {
            ImageSceneModel::Markup markup;
            markup.id = documentMarkup.id;
            markup.type = documentMarkup.type;
            markup.role = documentMarkup.role;
            markup.layerKey = documentMarkup.layerId;
            scopeone::core::DocumentLayer layer;
            if (sceneModel.findLayer(markup.layerKey, layer))
            {
                markup.layerKind = layer.kind;
                markup.sourceId = layer.sourceId;
            }
            markup.start = documentMarkup.start.toPoint();
            markup.end = documentMarkup.end.toPoint();
            markup.rect = documentMarkup.rect.toRect();
            for (const QPointF& point : documentMarkup.points)
            {
                markup.points.append(point.toPoint());
            }
            markup.label = documentMarkup.label;
            markup.visible = documentMarkup.visible;
            markup.selected = documentMarkup.selected;
            return markup;
        }
    }

    ImageSceneModel::ImageSceneModel(QObject* parent)
        : QObject(parent)
    {
    }

    void ImageSceneModel::reset()
    {
        applyValidatedDocument(ExperimentDocument{});
    }

    const scopeone::core::ExperimentDocument& ImageSceneModel::document() const
    {
        return m_document;
    }

    bool ImageSceneModel::setDocument(const scopeone::core::ExperimentDocument& document,
                                      QString* errorMessage)
    {
        if (!scopeone::core::validateExperimentDocument(document, errorMessage))
        {
            return false;
        }
        applyValidatedDocument(document);
        return true;
    }

    // Applies a trusted document without repeating schema validation
    void ImageSceneModel::applyValidatedDocument(
        const scopeone::core::ExperimentDocument& document)
    {
        m_document = document;
        // Clearing every flip, rotation and auto stretch here dropped the user's display settings
        // whenever a recording or an experiment replaced the document; only those of sources and
        // layers the new document no longer has go
        QStringList droppedSourceIds;
        for (auto it = m_sourceDisplayTransforms.begin(); it != m_sourceDisplayTransforms.end();)
        {
            if (hasSource(it.key()))
            {
                ++it;
                continue;
            }
            droppedSourceIds.append(it.key());
            it = m_sourceDisplayTransforms.erase(it);
        }
        QStringList droppedLayerIds;
        for (auto it = m_autoStretchLayerIds.begin(); it != m_autoStretchLayerIds.end();)
        {
            if (layerIndex(*it) >= 0)
            {
                ++it;
                continue;
            }
            droppedLayerIds.append(*it);
            it = m_autoStretchLayerIds.erase(it);
        }
        m_nextMarkupId = 1;
        emit layersChanged();
        emit markupsChanged();
        for (const QString& sourceId : std::as_const(droppedSourceIds))
        {
            emit sourceDisplayTransformChanged(sourceId);
        }
        for (const QString& layerId : std::as_const(droppedLayerIds))
        {
            emit layerAutoStretchChanged(layerId, false);
        }
    }

    QStringList ImageSceneModel::layerIds() const
    {
        QStringList ids;
        ids.reserve(m_document.layers.size());
        for (const scopeone::core::DocumentLayer& layer : m_document.layers)
        {
            ids.append(layer.id);
        }
        return ids;
    }

    QStringList ImageSceneModel::visibleLayerIds() const
    {
        QStringList ids;
        for (const scopeone::core::DocumentLayer& layer : m_document.layers)
        {
            if (layer.display.visible)
            {
                ids.append(layer.id);
            }
        }
        return ids;
    }

    bool ImageSceneModel::hasSource(const QString& sourceId) const
    {
        const QString trimmedSourceId = sourceId.trimmed();
        if (trimmedSourceId.isEmpty())
        {
            return false;
        }
        return std::any_of(m_document.layers.cbegin(), m_document.layers.cend(),
                           [&trimmedSourceId](const scopeone::core::DocumentLayer& layer)
                           {
                               return layer.sourceId == trimmedSourceId;
                           });
    }

    bool ImageSceneModel::findLayer(const QString& layerId,
                                    scopeone::core::DocumentLayer& outLayer) const
    {
        const int index = layerIndex(layerId);
        if (index < 0)
        {
            return false;
        }
        outLayer = m_document.layers.at(index);
        return true;
    }

    bool ImageSceneModel::ensureLayer(const scopeone::core::DocumentLayer& layer)
    {
        scopeone::core::DocumentLayer normalizedLayer = layer;
        normalizedLayer.id = normalizedLayer.id.trimmed();
        normalizedLayer.sourceId = normalizedLayer.sourceId.trimmed();
        normalizedLayer.name = normalizedLayer.name.trimmed();
        if (normalizedLayer.id.isEmpty()
            || normalizedLayer.sourceId.isEmpty()
            || normalizedLayer.name.isEmpty()
            || layerIndex(normalizedLayer.id) >= 0)
        {
            return false;
        }
        m_document.layers.append(normalizedLayer);
        emit layersChanged();
        return true;
    }

    bool ImageSceneModel::setLayerName(const QString& layerId, const QString& name)
    {
        const int index = layerIndex(layerId);
        const QString trimmedName = name.trimmed();
        if (index < 0 || trimmedName.isEmpty())
        {
            return false;
        }
        scopeone::core::DocumentLayer& layer = m_document.layers[index];
        if (layer.name == trimmedName)
        {
            return true;
        }
        layer.name = trimmedName;
        emit layersChanged();
        return true;
    }

    // Applies one change to the display state of a layer and announces it when something changed
    bool ImageSceneModel::editLayerDisplay(
        const QString& layerId,
        const std::function<void(scopeone::core::LayerDisplayState&)>& edit)
    {
        const int index = layerIndex(layerId);
        if (index < 0)
        {
            return false;
        }
        scopeone::core::DocumentLayer& layer = m_document.layers[index];
        scopeone::core::LayerDisplayState display = layer.display;
        edit(display);
        if (displaysEqual(layer.display, display))
        {
            return true;
        }
        layer.display = display;
        emit layerDisplayChanged(layer.id);
        return true;
    }

    bool ImageSceneModel::setVisibleLayers(const QStringList& layerIds)
    {
        QSet<QString> visibleIds;
        for (const QString& layerId : layerIds)
        {
            const QString trimmedLayerId = layerId.trimmed();
            if (layerIndex(trimmedLayerId) < 0)
            {
                return false;
            }
            visibleIds.insert(trimmedLayerId);
        }

        QStringList changedIds;
        for (scopeone::core::DocumentLayer& layer : m_document.layers)
        {
            const bool visible = visibleIds.contains(layer.id);
            if (layer.display.visible != visible)
            {
                layer.display.visible = visible;
                changedIds.append(layer.id);
            }
        }
        if (changedIds.isEmpty())
        {
            return true;
        }
        for (const QString& layerId : changedIds)
        {
            emit layerDisplayChanged(layerId);
        }
        return true;
    }

    bool ImageSceneModel::setLayerVisible(const QString& layerId, bool visible)
    {
        return editLayerDisplay(layerId, [visible](scopeone::core::LayerDisplayState& display)
        {
            display.visible = visible;
        });
    }

    bool ImageSceneModel::setLayerOpacityPercent(const QString& layerId, int percent)
    {
        return editLayerDisplay(layerId, [percent](scopeone::core::LayerDisplayState& display)
        {
            display.opacityPercent = qBound(0, percent, 100);
        });
    }

    bool ImageSceneModel::setLayerGamma(const QString& layerId, double gamma)
    {
        return editLayerDisplay(layerId, [gamma](scopeone::core::LayerDisplayState& display)
        {
            display.gamma = std::clamp(gamma, 0.2, 2.0);
        });
    }

    bool ImageSceneModel::setLayerColormap(const QString& layerId, const QString& colormap)
    {
        const QString name = canonicalName(colormap, supportedColormaps());
        if (name.isEmpty())
        {
            return false;
        }
        return editLayerDisplay(layerId, [&name](scopeone::core::LayerDisplayState& display)
        {
            display.colormap = name;
        });
    }

    bool ImageSceneModel::setLayerBlending(const QString& layerId, const QString& blending)
    {
        const QString name = canonicalName(blending, supportedBlendingModes());
        if (name.isEmpty())
        {
            return false;
        }
        return editLayerDisplay(layerId, [&name](scopeone::core::LayerDisplayState& display)
        {
            display.blending = name;
        });
    }

    bool ImageSceneModel::setLayerDisplayLevels(const QString& layerId,
                                                int minLevel,
                                                int maxLevel,
                                                int domainMax)
    {
        return editLayerDisplay(layerId, [=](scopeone::core::LayerDisplayState& display)
        {
            display.levelDomainMax = qMax(1, domainMax);
            display.levelMin = qBound(0, minLevel, display.levelDomainMax - 1);
            display.levelMax = qBound(display.levelMin + 1, maxLevel, display.levelDomainMax);
        });
    }

    bool ImageSceneModel::updateLayerFrame(const QString& layerId,
                                           const scopeone::core::ImageFrame& frame)
    {
        const int index = layerIndex(layerId);
        if (index < 0 || !frame.isValid())
        {
            return false;
        }
        scopeone::core::DocumentLayer& layer = m_document.layers[index];
        const scopeone::core::ImageTransform2D pixelToSensor =
            scopeone::core::imagePixelToSensorTransform(frame);
        const bool metadataChanged = layer.width != frame.width
                                     || layer.height != frame.height
                                     || !transformsEqual(layer.pixelToSensor, pixelToSensor);
        const int domainMax = qMax(1, frame.maxValue());
        const bool displayChanged = layer.display.levelDomainMax != domainMax;
        if (!metadataChanged && !displayChanged)
        {
            return true;
        }
        layer.width = frame.width;
        layer.height = frame.height;
        layer.pixelToSensor = pixelToSensor;
        if (displayChanged)
        {
            const int previousDomainMax = qMax(1, layer.display.levelDomainMax);
            const bool usedFullRange = layer.display.levelMin == 0
                                       && layer.display.levelMax == previousDomainMax;
            layer.display.levelDomainMax = domainMax;
            if (usedFullRange)
            {
                layer.display.levelMin = 0;
                layer.display.levelMax = domainMax;
            }
            else
            {
                layer.display.levelMin = qBound(0, layer.display.levelMin, domainMax - 1);
                layer.display.levelMax = qBound(layer.display.levelMin + 1,
                                                layer.display.levelMax,
                                                domainMax);
            }
        }
        if (metadataChanged)
        {
            emit layersChanged();
        }
        if (displayChanged)
        {
            emit layerDisplayChanged(layer.id);
        }
        return true;
    }

    bool ImageSceneModel::moveLayer(const QString& layerId, int offset)
    {
        const int currentIndex = layerIndex(layerId);
        if (currentIndex < 0 || offset == 0)
        {
            return false;
        }
        const int nextIndex = qBound(0,
                                     currentIndex + offset,
                                     static_cast<int>(m_document.layers.size()) - 1);
        if (currentIndex == nextIndex)
        {
            return false;
        }
        m_document.layers.move(currentIndex, nextIndex);
        emit layersChanged();
        return true;
    }

    bool ImageSceneModel::removeLayer(const QString& layerId)
    {
        const QString trimmedLayerId = layerId.trimmed();
        const int index = layerIndex(trimmedLayerId);
        if (index < 0)
        {
            return false;
        }
        const QString sourceId = m_document.layers.at(index).sourceId;
        m_autoStretchLayerIds.remove(trimmedLayerId);
        m_document.layers.removeAt(index);
        if (!hasSource(sourceId))
        {
            m_sourceDisplayTransforms.remove(sourceId);
        }
        emit layersChanged();
        clear(trimmedLayerId);
        return true;
    }

    bool ImageSceneModel::layerAutoStretchEnabled(const QString& layerId) const
    {
        return m_autoStretchLayerIds.contains(layerId.trimmed());
    }

    bool ImageSceneModel::setLayerAutoStretchEnabled(const QString& layerId, bool enabled)
    {
        const QString trimmedLayerId = layerId.trimmed();
        if (layerIndex(trimmedLayerId) < 0)
        {
            return false;
        }
        const bool current = m_autoStretchLayerIds.contains(trimmedLayerId);
        if (current == enabled)
        {
            return true;
        }
        if (enabled)
        {
            m_autoStretchLayerIds.insert(trimmedLayerId);
        }
        else
        {
            m_autoStretchLayerIds.remove(trimmedLayerId);
        }
        emit layerAutoStretchChanged(trimmedLayerId, enabled);
        return true;
    }

    ImageSceneModel::SourceDisplayTransform ImageSceneModel::sourceDisplayTransform(
        const QString& sourceId) const
    {
        return m_sourceDisplayTransforms.value(sourceId.trimmed());
    }

    bool ImageSceneModel::setSourceDisplayTransform(
        const QString& sourceId,
        const SourceDisplayTransform& transform)
    {
        const QString trimmedSourceId = sourceId.trimmed();
        if (!hasSource(trimmedSourceId))
        {
            return false;
        }
        SourceDisplayTransform normalized = transform;
        normalized.zoomPercent = qBound(10, normalized.zoomPercent, 500);
        const SourceDisplayTransform current = m_sourceDisplayTransforms.value(trimmedSourceId);
        if (sourceTransformsEqual(current, normalized))
        {
            return true;
        }
        m_sourceDisplayTransforms.insert(trimmedSourceId, normalized);
        emit sourceDisplayTransformChanged(trimmedSourceId);
        return true;
    }

    bool ImageSceneModel::resetSourceDisplayTransform(const QString& sourceId)
    {
        return setSourceDisplayTransform(sourceId, SourceDisplayTransform{});
    }

    QStringList ImageSceneModel::supportedColormaps()
    {
        return {
            QStringLiteral("Gray"),
            QStringLiteral("Green"),
            QStringLiteral("Magenta"),
            QStringLiteral("Cyan"),
            QStringLiteral("Red"),
            QStringLiteral("Blue"),
            QStringLiteral("Yellow"),
            QStringLiteral("Fire"),
            QStringLiteral("Inverted Gray"),
            QStringLiteral("Ice"),
            QStringLiteral("Viridis"),
            QStringLiteral("Inferno"),
            QStringLiteral("Magma"),
            QStringLiteral("Cividis"),
            QStringLiteral("Jet"),
            QStringLiteral("Rainbow"),
            QStringLiteral("Turbo"),
        };
    }

    QStringList ImageSceneModel::supportedBlendingModes()
    {
        return {
            QStringLiteral("Translucent"),
            QStringLiteral("Additive"),
            QStringLiteral("Minimum"),
            QStringLiteral("Opaque"),
            QStringLiteral("Multiplicative"),
        };
    }

    QString ImageSceneModel::createLine(const QString& layerKey,
                                        const QPoint& start,
                                        const QPoint& end,
                                        const QString& label,
                                        MarkupRole role)
    {
        if (start == end)
        {
            return {};
        }
        Markup markup = newMarkup(MarkupType::Line, role, layerKey, label);
        markup.start = start;
        markup.end = end;
        return addMarkup(markup);
    }

    QString ImageSceneModel::createRect(const QString& layerKey,
                                        const QRect& rect,
                                        const QString& label,
                                        MarkupRole role)
    {
        return createBox(MarkupType::Rect, layerKey, rect, label, role);
    }

    QString ImageSceneModel::createEllipse(const QString& layerKey,
                                           const QRect& rect,
                                           const QString& label,
                                           MarkupRole role)
    {
        return createBox(MarkupType::Ellipse, layerKey, rect, label, role);
    }

    QString ImageSceneModel::createBox(MarkupType type,
                                       const QString& layerKey,
                                       const QRect& rect,
                                       const QString& label,
                                       MarkupRole role)
    {
        const QRect normalizedRect = rect.normalized();
        if (normalizedRect.width() <= 0 || normalizedRect.height() <= 0)
        {
            return {};
        }
        Markup markup = newMarkup(type, role, layerKey, label);
        markup.rect = normalizedRect;
        return addMarkup(markup);
    }

    QString ImageSceneModel::createPolygon(const QString& layerKey,
                                           const QList<QPoint>& points,
                                           const QString& label,
                                           MarkupRole role)
    {
        if (points.size() < 3)
        {
            return {};
        }
        Markup markup = newMarkup(MarkupType::Polygon, role, layerKey, label);
        markup.points = points;
        markup.rect = polygonBounds(points);
        return addMarkup(markup);
    }

    QString ImageSceneModel::createPoint(const QString& layerKey,
                                         const QPoint& point,
                                         const QString& label,
                                         MarkupRole role)
    {
        Markup markup = newMarkup(MarkupType::Point, role, layerKey, label);
        markup.start = point;
        markup.end = point;
        return addMarkup(markup);
    }

    QString ImageSceneModel::addMarkup(Markup markup)
    {
        scopeone::core::DocumentMarkup documentMarkup;
        documentMarkup.id = markup.id.trimmed();
        documentMarkup.type = markup.type;
        documentMarkup.role = markup.role;
        documentMarkup.layerId = markup.layerKey.trimmed();
        documentMarkup.label = markup.label.trimmed();
        documentMarkup.start = markup.start;
        documentMarkup.end = markup.end;
        documentMarkup.rect = markup.rect;
        for (const QPoint& point : markup.points)
        {
            documentMarkup.points.append(point);
        }
        documentMarkup.visible = markup.visible;
        documentMarkup.selected = markup.selected;
        if (layerIndex(documentMarkup.layerId) < 0)
        {
            return {};
        }
        if (documentMarkup.id.isEmpty())
        {
            do
            {
                documentMarkup.id = QStringLiteral("markup_%1").arg(m_nextMarkupId++);
            }
            while (markupIndex(documentMarkup.id) >= 0);
        }
        else if (markupIndex(documentMarkup.id) >= 0)
        {
            return {};
        }
        if (documentMarkup.role == DocumentMarkupRole::CrossSection)
        {
            removeMarkupsIf(m_document.markups, [](const scopeone::core::DocumentMarkup& existing)
            {
                return existing.role == DocumentMarkupRole::CrossSection;
            });
        }
        m_document.markups.append(documentMarkup);
        emit markupsChanged();
        return documentMarkup.id;
    }

    QList<ImageSceneModel::Markup> ImageSceneModel::markups(const QString& layerKey) const
    {
        const QString trimmedLayerKey = layerKey.trimmed();
        QList<Markup> items;
        items.reserve(m_document.markups.size());
        for (const scopeone::core::DocumentMarkup& markup : m_document.markups)
        {
            if (trimmedLayerKey.isEmpty() || markup.layerId == trimmedLayerKey)
            {
                items.append(markupFromDocument(markup, *this));
            }
        }
        return items;
    }

    bool ImageSceneModel::hasMarkups() const
    {
        return !m_document.markups.isEmpty();
    }

    bool ImageSceneModel::findMarkup(const QString& id, Markup& outMarkup) const
    {
        const int index = markupIndex(id);
        if (index < 0)
        {
            return false;
        }
        outMarkup = markupFromDocument(m_document.markups.at(index), *this);
        return true;
    }

    bool ImageSceneModel::setLabel(const QString& id, const QString& label)
    {
        const int index = markupIndex(id);
        if (index < 0)
        {
            return false;
        }
        const QString trimmedLabel = label.trimmed();
        if (m_document.markups[index].label == trimmedLabel)
        {
            return true;
        }
        m_document.markups[index].label = trimmedLabel;
        emit markupsChanged();
        return true;
    }

    bool ImageSceneModel::setVisible(const QString& id, bool visible)
    {
        const int index = markupIndex(id);
        if (index < 0)
        {
            return false;
        }
        if (m_document.markups[index].visible == visible)
        {
            return true;
        }
        m_document.markups[index].visible = visible;
        emit markupsChanged();
        return true;
    }

    bool ImageSceneModel::setSelected(const QString& id, bool selected)
    {
        const int index = markupIndex(id);
        if (index < 0)
        {
            return false;
        }
        if (m_document.markups[index].selected == selected)
        {
            return true;
        }
        m_document.markups[index].selected = selected;
        emit markupsChanged();
        return true;
    }

    bool ImageSceneModel::selectOnly(const QString& id)
    {
        const QString trimmedId = id.trimmed();
        if (!trimmedId.isEmpty() && markupIndex(trimmedId) < 0)
        {
            return false;
        }
        bool changed = false;
        for (scopeone::core::DocumentMarkup& markup : m_document.markups)
        {
            const bool selected = !trimmedId.isEmpty() && markup.id == trimmedId;
            if (markup.selected != selected)
            {
                markup.selected = selected;
                changed = true;
            }
        }
        if (changed)
        {
            emit markupsChanged();
        }
        return true;
    }

    bool ImageSceneModel::updateLine(const QString& id,
                                     const QPoint& start,
                                     const QPoint& end)
    {
        const int index = markupIndex(id);
        if (index < 0
            || m_document.markups.at(index).type != scopeone::core::DocumentMarkupType::Line
            || start == end)
        {
            return false;
        }
        scopeone::core::DocumentMarkup& markup = m_document.markups[index];
        if (markup.start == start && markup.end == end)
        {
            return true;
        }
        markup.start = start;
        markup.end = end;
        emit markupsChanged();
        return true;
    }

    bool ImageSceneModel::updateRect(const QString& id, const QRect& rect)
    {
        const int index = markupIndex(id);
        const QRect normalizedRect = rect.normalized();
        if (index < 0
            || (m_document.markups.at(index).type != scopeone::core::DocumentMarkupType::Rect
                && m_document.markups.at(index).type != scopeone::core::DocumentMarkupType::Ellipse)
            || normalizedRect.width() <= 0
            || normalizedRect.height() <= 0)
        {
            return false;
        }
        scopeone::core::DocumentMarkup& markup = m_document.markups[index];
        if (markup.rect == normalizedRect)
        {
            return true;
        }
        markup.rect = normalizedRect;
        emit markupsChanged();
        return true;
    }

    bool ImageSceneModel::updatePolygon(const QString& id, const QList<QPoint>& points)
    {
        const int index = markupIndex(id);
        if (index < 0
            || m_document.markups.at(index).type != scopeone::core::DocumentMarkupType::Polygon
            || points.size() < 3)
        {
            return false;
        }
        scopeone::core::DocumentMarkup& markup = m_document.markups[index];
        QList<QPointF> converted;
        for (const QPoint& point : points)
        {
            converted.append(point);
        }
        if (markup.points == converted)
        {
            return true;
        }
        markup.points = converted;
        markup.rect = polygonBounds(points);
        emit markupsChanged();
        return true;
    }

    bool ImageSceneModel::updatePoint(const QString& id, const QPoint& point)
    {
        const int index = markupIndex(id);
        if (index < 0 || m_document.markups.at(index).type != scopeone::core::DocumentMarkupType::Point)
        {
            return false;
        }
        scopeone::core::DocumentMarkup& markup = m_document.markups[index];
        if (markup.start == point && markup.end == point)
        {
            return true;
        }
        markup.start = point;
        markup.end = point;
        emit markupsChanged();
        return true;
    }

    bool ImageSceneModel::remove(const QString& id)
    {
        const int index = markupIndex(id);
        if (index < 0)
        {
            return false;
        }
        m_document.markups.removeAt(index);
        emit markupsChanged();
        return true;
    }

    void ImageSceneModel::clear(const QString& layerKey)
    {
        const QString trimmedLayerKey = layerKey.trimmed();
        if (removeMarkupsIf(m_document.markups, [&](const scopeone::core::DocumentMarkup& markup)
        {
            return trimmedLayerKey.isEmpty() || markup.layerId == trimmedLayerKey;
        }))
        {
            emit markupsChanged();
        }
    }

    void ImageSceneModel::clearRole(MarkupRole role, const QString& layerKey)
    {
        const QString trimmedLayerKey = layerKey.trimmed();
        if (removeMarkupsIf(m_document.markups, [&](const scopeone::core::DocumentMarkup& markup)
        {
            return markup.role == role
                && (trimmedLayerKey.isEmpty() || markup.layerId == trimmedLayerKey);
        }))
        {
            emit markupsChanged();
        }
    }

    QString ImageSceneModel::typeName(MarkupType type)
    {
        return documentMarkupTypeName(type);
    }

    QString ImageSceneModel::roleName(MarkupRole role)
    {
        return documentMarkupRoleName(role);
    }

    ImageSceneModel::LayerLayout ImageSceneModel::layerLayout() const
    {
        return m_layerLayout;
    }

    bool ImageSceneModel::setLayerLayout(LayerLayout layout)
    {
        if (m_layerLayout == layout)
        {
            return false;
        }
        m_layerLayout = layout;
        emit layerLayoutChanged(m_layerLayout);
        return true;
    }

    QString ImageSceneModel::layerLayoutName(LayerLayout layout)
    {
        return layout == LayerLayout::Overlay ? QStringLiteral("overlay")
                                              : QStringLiteral("side_by_side");
    }

    bool ImageSceneModel::layerLayoutFromName(const QString& name, LayerLayout& layout)
    {
        QString normalized = name.trimmed().toLower();
        normalized.remove(QLatin1Char('_'));
        normalized.remove(QLatin1Char('-'));
        normalized.remove(QLatin1Char(' '));
        if (normalized == QStringLiteral("overlay"))
        {
            layout = LayerLayout::Overlay;
            return true;
        }
        if (normalized == QStringLiteral("sidebyside"))
        {
            layout = LayerLayout::SideBySide;
            return true;
        }
        return false;
    }

    QString ImageSceneModel::layerKindName(LayerKind layerKind)
    {
        return documentLayerKindName(layerKind);
    }

    int ImageSceneModel::layerIndex(const QString& layerId) const
    {
        const QString trimmedLayerId = layerId.trimmed();
        for (int index = 0; index < m_document.layers.size(); ++index)
        {
            if (m_document.layers.at(index).id == trimmedLayerId)
            {
                return index;
            }
        }
        return -1;
    }

    int ImageSceneModel::markupIndex(const QString& markupId) const
    {
        const QString trimmedMarkupId = markupId.trimmed();
        for (int index = 0; index < m_document.markups.size(); ++index)
        {
            if (m_document.markups.at(index).id == trimmedMarkupId)
            {
                return index;
            }
        }
        return -1;
    }
} // namespace scopeone::core
