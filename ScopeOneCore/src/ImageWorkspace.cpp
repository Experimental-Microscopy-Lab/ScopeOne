#include "scopeone/ImageWorkspace.h"

#include "scopeone/ImageSceneModel.h"

#include <QDateTime>
#include <QUuid>
#include <algorithm>
#include <limits>
#include <utility>

namespace scopeone::core
{
    namespace
    {
        QString defaultTitle(const RecordingSessionData& session, const QString& cameraId)
        {
            const QString baseName = session.capturePlan().baseName.trimmed();
            return baseName.isEmpty() ? cameraId : baseName + QStringLiteral(" - ") + cameraId;
        }
    }

    struct ImageWorkspace::Document
    {
        QString id;
        QString title;
        std::shared_ptr<RecordingSessionData> session;
        QString cameraId;
        int frameIndex{0};
        int frameCount{0};
        int requestedFrameIndex{0};
        quint64 frameRequestId{0};
        ImageFrame currentFrame;
        QString activeLayerKey;
        QString layerSourceId;
        bool presentationApplied{false};
        // The channels are shown on top of each other, each in its own color. The first channel is the
        // layer of the document and the others are layers of their own.
        bool composite{false};
        bool compositeStyled{false};
        QStringList channelSourceIds;
    };

    ImageWorkspace::ImageWorkspace(ScopeOneCore* core, QObject* parent)
        : QObject(parent), m_core(core)
    {
        connect(core, &ScopeOneCore::recordingSessionFrameReady,
                this, [this](quint64 requestId,
                             const std::shared_ptr<RecordingSessionData>&,
                             const QString&,
                             int frameIndex,
                             const ImageFrame& frame)
                {
                    const QString documentId = m_frameRequests.take(requestId);
                    Document* document = findDocument(documentId);
                    if (!document || document->frameRequestId != requestId)
                    {
                        return;
                    }
                    document->frameRequestId = 0;
                    if (!frame.isValid() && !document->currentFrame.isValid())
                    {
                        closeDocument(documentId);
                        return;
                    }
                    if (frame.isValid())
                    {
                        const bool firstFrame = !document->currentFrame.isValid();
                        document->frameIndex = frameIndex;
                        document->currentFrame = frame;
                        ImageFrame displayFrame(frame);
                        displayFrame.cameraId = document->layerSourceId;
                        m_core->publishStaticFrame(
                            document->layerSourceId, displayFrame, document->title);
                        if (!document->presentationApplied)
                        {
                            applySavedPresentation(*document);
                            document->presentationApplied = true;
                        }
                        publishChannels(*document);
                        if (document->id == m_activeDocumentId)
                        {
                            QStringList visibleLayerKeys;
                            const QString sessionId = document->session->capturePlan().experimentId;
                            for (const auto& candidate : m_documents)
                            {
                                if (candidate->session->capturePlan().experimentId == sessionId
                                    && m_core->imageSceneModel()->layerIds().contains(
                                        candidate->activeLayerKey))
                                {
                                    visibleLayerKeys.append(candidate->activeLayerKey);
                                    for (const QString& channelSource : candidate->channelSourceIds)
                                    {
                                        const QString channelKey = ScopeOneCore::staticLayerKey(channelSource);
                                        if (m_core->imageSceneModel()->layerIds().contains(channelKey))
                                        {
                                            visibleLayerKeys.append(channelKey);
                                        }
                                    }
                                }
                            }
                            m_core->imageSceneModel()->setVisibleLayers(visibleLayerKeys);
                        }
                        emit documentFrameChanged(document->id);
                        if (firstFrame)
                        {
                            emit documentsChanged();
                        }
                    }
                    if (document->frameIndex != document->requestedFrameIndex)
                    {
                        if (!requestFrame(*document, document->requestedFrameIndex))
                        {
                            document->requestedFrameIndex = document->frameIndex;
                        }
                    }
                });
        connect(core, &ScopeOneCore::recordingSessionClosed,
                this, [this](const QString& sessionId)
                {
                    QStringList documentIds;
                    for (const auto& document : m_documents)
                    {
                        if (document->session->capturePlan().experimentId == sessionId)
                        {
                            documentIds.append(document->id);
                        }
                    }
                    for (const QString& documentId : documentIds)
                    {
                        closeDocument(documentId);
                    }
                });
        // A document whose gallery layer is removed from outside, such as by clearing the static
        // layers, is closed with it. Before, it stayed in the list without a layer to show.
        connect(core, &ScopeOneCore::staticFrameRemoved,
                this, [this](const QString& sourceId)
                {
                    const auto it = std::find_if(m_documents.cbegin(), m_documents.cend(),
                                                 [&sourceId](const auto& document)
                                                 {
                                                     return document->layerSourceId == sourceId;
                                                 });
                    if (it != m_documents.cend())
                    {
                        removeDocument((*it)->id);
                    }
                });
        connect(core, &ScopeOneCore::staticFramesCleared,
                this, [this]()
                {
                    QStringList documentIds;
                    for (const auto& document : m_documents)
                    {
                        documentIds.append(document->id);
                    }
                    for (const QString& documentId : documentIds)
                    {
                        removeDocument(documentId);
                    }
                });
        connect(core, &ScopeOneCore::imageProcessingFinished,
                this, [this](quint64 requestId,
                             const QString&,
                             const ImageFrame& frame,
                             const QString& errorMessage)
                {
                    const QString sourceId = m_processingRequests.take(requestId);
                    if (sourceId.isEmpty())
                    {
                        return;
                    }
                    const Document* source = findDocument(sourceId);
                    const QString resultError = !source && errorMessage.isEmpty()
                                                    ? QStringLiteral("Source image viewer was closed")
                                                    : errorMessage;
                    QString outputId;
                    if (resultError.isEmpty() && frame.isValid())
                    {
                        outputId = openFrame(frame, QStringLiteral("Processed %1").arg(source->title));
                    }
                    emit documentProcessingFinished(requestId, outputId, resultError);
                });
        connect(core, &ScopeOneCore::stackProcessingProgress,
                this, [this](quint64 requestId, qint64 completed, qint64 total)
                {
                    if (m_processingRequests.contains(requestId))
                    {
                        emit documentProcessingProgress(requestId, completed, total);
                    }
                });
        connect(core, &ScopeOneCore::stackProcessingFinished,
                this, [this](quint64 requestId,
                             const std::shared_ptr<RecordingSessionData>& session,
                             const QString& errorMessage)
                {
                    const QString sourceId = m_processingRequests.take(requestId);
                    if (sourceId.isEmpty())
                    {
                        return;
                    }
                    const QString resultError = !findDocument(sourceId) && errorMessage.isEmpty()
                                                    ? QStringLiteral("Source image viewer was closed")
                                                    : errorMessage;
                    QString outputId;
                    if (resultError.isEmpty() && session)
                    {
                        const QStringList ids = openSession(session, QStringLiteral("Processed Stack"));
                        outputId = ids.value(0);
                        emit sessionAvailable(session, QStringLiteral("Processed Stack"));
                    }
                    emit documentProcessingFinished(requestId, outputId, resultError);
                });
        connect(core, &ScopeOneCore::recordingSessionCameraSaveFinished,
                this, [this](const std::shared_ptr<RecordingSessionData>& session,
                             const QString& cameraId,
                             bool success,
                             const QString& message)
                {
                    const QString key = session
                                            ? session->capturePlan().experimentId
                                                  + QLatin1Char('\n') + cameraId
                                            : QString{};
                    const QString documentId = m_saveRequests.take(key);
                    if (!documentId.isEmpty())
                    {
                        emit documentSaveFinished(documentId, success, message);
                    }
                });
    }

    ImageWorkspace::~ImageWorkspace() = default;

    void ImageWorkspace::setLayerSliceIndex(const QString& layerKey, int sliceIndex)
    {
        const QString sourceId = ScopeOneCore::sourceIdFromLayerKey(layerKey);
        Document* document = findDocumentByLayerKey(layerKey);
        if (!document || document->layerSourceId != sourceId)
        {
            m_core->setLayerSliceIndex(layerKey, sliceIndex);
            return;
        }
        requestFrame(*document, sliceIndex);
    }

    int ImageWorkspace::layerSliceCount(const QString& layerKey) const
    {
        const Document* document = findDocumentByLayerKey(layerKey);
        return document ? document->frameCount : m_core->layerSliceCount(layerKey);
    }

    // Shows the other channels of the plane that the document shows, in layers over the first one
    void ImageWorkspace::publishChannels(Document& document)
    {
        if (!document.composite)
        {
            return;
        }
        const auto shape = stackShapeOf(document.session->capturePlan(), document.frameCount);
        if (shape.channels < 2 || shape.channels * shape.slices * shape.frames != document.frameCount)
        {
            return;
        }
        int c, z, t;
        coordinates(shape, document.frameIndex, c, z, t);
        if (c != 0)
        {
            return;
        }
        static const QStringList palette{QStringLiteral("Green"), QStringLiteral("Magenta"), QStringLiteral("Cyan"),
                                         QStringLiteral("Red"), QStringLiteral("Blue"), QStringLiteral("Yellow")};
        document.channelSourceIds.clear();
        for (int channel = 1; channel < shape.channels; ++channel)
        {
            const QString sourceId = QStringLiteral("%1#c%2").arg(document.layerSourceId).arg(channel);
            ImageFrame frame = document.session->recordedFrame(
                document.cameraId, planeIndex(shape, channel, z, t));
            if (!frame.isValid())
            {
                continue;
            }
            frame.cameraId = sourceId;
            m_core->publishStaticFrame(sourceId, frame, QStringLiteral("%1 C%2").arg(document.title).arg(channel + 1));
            document.channelSourceIds.append(sourceId);
        }
        if (document.compositeStyled)
        {
            return;
        }
        document.compositeStyled = true;
        auto* scene = m_core->imageSceneModel();
        QStringList layerKeys{document.activeLayerKey};
        for (const QString& sourceId : document.channelSourceIds)
        {
            layerKeys.append(ScopeOneCore::staticLayerKey(sourceId));
        }
        for (int i = 0; i < layerKeys.size(); ++i)
        {
            scene->setLayerColormap(layerKeys.at(i), palette.at(i % palette.size()));
            scene->setLayerBlending(layerKeys.at(i), QStringLiteral("Additive"));
            scene->setLayerVisible(layerKeys.at(i), true);
            m_core->setLayerAutoStretchEnabled(layerKeys.at(i), true);
        }
    }

    // Puts back the display settings and the shapes that the session saved for the raw layer of its
    // camera
    void ImageWorkspace::applySavedPresentation(Document& document)
    {
        const auto& presentation = document.session->experimentDocument();
        const auto sourceLayer = std::find_if(
            presentation.layers.cbegin(), presentation.layers.cend(),
            [&document](const DocumentLayer& layer)
            {
                return layer.sourceId == document.cameraId
                       && layer.kind == DocumentLayerKind::Raw;
            });
        if (sourceLayer == presentation.layers.cend())
        {
            return;
        }
        auto* scene = m_core->imageSceneModel();
        scene->setLayerOpacityPercent(
            document.activeLayerKey,
            sourceLayer->display.opacityPercent);
        scene->setLayerGamma(
            document.activeLayerKey,
            sourceLayer->display.gamma);
        scene->setLayerColormap(
            document.activeLayerKey,
            sourceLayer->display.colormap);
        scene->setLayerBlending(
            document.activeLayerKey,
            sourceLayer->display.blending);
        scene->setLayerDisplayLevels(
            document.activeLayerKey,
            sourceLayer->display.levelMin,
            sourceLayer->display.levelMax,
            sourceLayer->display.levelDomainMax);
        for (const auto& savedMarkup : presentation.markups)
        {
            if (savedMarkup.layerId != sourceLayer->id)
            {
                continue;
            }
            QString markupId;
            switch (savedMarkup.type)
            {
            case DocumentMarkupType::Line:
                markupId = scene->createLine(document.activeLayerKey,
                                             savedMarkup.start.toPoint(),
                                             savedMarkup.end.toPoint(),
                                             savedMarkup.label,
                                             savedMarkup.role);
                break;
            case DocumentMarkupType::Rect:
                markupId = scene->createRect(document.activeLayerKey,
                                             savedMarkup.rect.toRect(),
                                             savedMarkup.label,
                                             savedMarkup.role);
                break;
            case DocumentMarkupType::Ellipse:
                markupId = scene->createEllipse(document.activeLayerKey,
                                                savedMarkup.rect.toRect(),
                                                savedMarkup.label,
                                                savedMarkup.role);
                break;
            case DocumentMarkupType::Polygon:
            {
                QList<QPoint> corners;
                for (const QPointF& corner : savedMarkup.points)
                {
                    corners.append(corner.toPoint());
                }
                markupId = scene->createPolygon(document.activeLayerKey,
                                                corners,
                                                savedMarkup.label,
                                                savedMarkup.role);
                break;
            }
            case DocumentMarkupType::Point:
                markupId = scene->createPoint(document.activeLayerKey,
                                              savedMarkup.start.toPoint(),
                                              savedMarkup.label,
                                              savedMarkup.role);
                break;
            }
            scene->setVisible(markupId, savedMarkup.visible);
            scene->setSelected(markupId, savedMarkup.selected);
        }
    }

    bool ImageWorkspace::isComposite(const QString& layerKey) const
    {
        const Document* document = findDocumentByLayerKey(layerKey);
        return document && document->composite;
    }

    void ImageWorkspace::setComposite(const QString& layerKey, bool enabled)
    {
        Document* document = findDocumentByLayerKey(layerKey);
        if (!document || document->composite == enabled)
        {
            return;
        }
        const auto shape = stackShapeOf(document->session->capturePlan(), document->frameCount);
        if (shape.channels < 2 || shape.channels * shape.slices * shape.frames != document->frameCount)
        {
            return;
        }
        auto* scene = m_core->imageSceneModel();
        document->composite = enabled;
        if (enabled)
        {
            document->compositeStyled = false;
            int c, z, t;
            coordinates(shape, document->frameIndex, c, z, t);
            if (c != 0)
            {
                requestFrame(*document, planeIndex(shape, 0, z, t));
            }
            else
            {
                publishChannels(*document);
            }
        }
        else
        {
            for (const QString& sourceId : document->channelSourceIds)
            {
                m_core->removeStaticFrame(sourceId);
            }
            document->channelSourceIds.clear();
            m_core->setLayerAutoStretchEnabled(document->activeLayerKey, false);
            scene->setLayerColormap(document->activeLayerKey, QStringLiteral("Gray"));
            scene->setLayerBlending(document->activeLayerKey, QStringLiteral("Translucent"));
            scene->setVisibleLayers({document->activeLayerKey});
        }
        emit stackShapeChanged(document->activeLayerKey);
    }

    StackShape ImageWorkspace::layerStackShape(const QString& layerKey) const
    {
        const Document* document = findDocumentByLayerKey(layerKey);
        if (!document)
        {
            return {};
        }
        return stackShapeOf(document->session->capturePlan(), document->frameCount);
    }

    QStringList ImageWorkspace::openSession(const std::shared_ptr<RecordingSessionData>& session,
                                            const QString& title,
                                            const QString& cameraId)
    {
        if (!session)
        {
            return {};
        }
        const QStringList cameras = cameraId.trimmed().isEmpty()
                                        ? session->recordedCameraIds()
                                        : QStringList{cameraId.trimmed()};
        QStringList openedIds;
        for (const QString& camera : cameras)
        {
            const qint64 count = session->recordedFrameCount(camera);
            if (count <= 0 || count > (std::numeric_limits<int>::max)())
            {
                continue;
            }
            const QString sessionId = session->capturePlan().experimentId;
            auto existing = std::find_if(m_documents.begin(), m_documents.end(),
                                         [&sessionId, &camera](const auto& document)
                                         {
                                             return document->session->capturePlan().experimentId == sessionId
                                                    && document->cameraId == camera;
                                         });
            if (existing != m_documents.end())
            {
                activateDocument((*existing)->id);
                openedIds.append((*existing)->id);
                continue;
            }

            auto document = std::make_unique<Document>();
            document->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            document->title = title.trimmed().isEmpty() ? defaultTitle(*session, camera)
                                                        : title.trimmed();
            if (cameras.size() > 1 && !title.trimmed().isEmpty())
            {
                document->title += QStringLiteral(" - ") + camera;
            }
            document->session = session;
            document->cameraId = camera;
            document->frameCount = static_cast<int>(count);
            // A file that says it has several channels opens with them on top of each other
            document->composite = session->capturePlan().stackChannels > 1;
            document->layerSourceId = QStringLiteral("gallery:%1_%2_%3")
                                          .arg(sessionId, camera, document->id);
            document->activeLayerKey = ScopeOneCore::staticLayerKey(document->layerSourceId);
            const QString id = document->id;
            // The document is listed before its first frame is published, so that the layer it
            // brings is known as its own
            m_documents.push_back(std::move(document));
            if (!requestFrame(*m_documents.back(), 0))
            {
                closeDocument(id);
                continue;
            }
            openedIds.append(id);
        }
        if (!openedIds.isEmpty())
        {
            QStringList layerKeys;
            for (const QString& id : openedIds)
            {
                layerKeys.append(findDocument(id)->activeLayerKey);
            }
            m_core->imageSceneModel()->setVisibleLayers(
                [this, &layerKeys]
                {
                    QStringList existing;
                    for (const QString& layerKey : layerKeys)
                    {
                        if (m_core->imageSceneModel()->layerIds().contains(layerKey))
                        {
                            existing.append(layerKey);
                        }
                    }
                    return existing;
                }());
            m_core->imageSceneModel()->setLayerLayout(
                layerKeys.size() > 1
                    ? ImageSceneModel::LayerLayout::SideBySide
                    : ImageSceneModel::LayerLayout::Overlay);
            setActiveDocument(openedIds.constLast());
        }
        return openedIds;
    }

    QString ImageWorkspace::openFrame(const ImageFrame& frame, const QString& title)
    {
        if (!frame.isValid())
        {
            return {};
        }
        ExperimentPlan plan;
        plan.experimentId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        plan.cameraIds = {frame.cameraId};
        plan.streamToDisk = false;
        plan.baseName = title.trimmed().isEmpty()
                            ? QStringLiteral("image_%1").arg(
                                  QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_hhmmss_zzz")))
                            : title.trimmed();
        const auto session = m_core->createFrameSession({frame}, plan);
        if (!session)
        {
            return {};
        }
        emit sessionAvailable(session, plan.baseName);
        return openSession(session, plan.baseName, frame.cameraId).value(0);
    }

    ImageDocumentInfo ImageWorkspace::info(const Document& document) const
    {
        return {document.id,
                document.title,
                document.session->capturePlan().experimentId,
                document.cameraId,
                document.frameIndex,
                document.frameCount,
                document.currentFrame.isValid(),
                document.id == m_activeDocumentId,
                document.activeLayerKey};
    }

    QList<ImageDocumentInfo> ImageWorkspace::documents() const
    {
        QList<ImageDocumentInfo> result;
        result.reserve(static_cast<qsizetype>(m_documents.size()));
        for (const auto& document : m_documents)
        {
            result.append(info(*document));
        }
        return result;
    }

    std::shared_ptr<RecordingSessionData> ImageWorkspace::documentSession(const QString& documentId) const
    {
        const Document* document = findDocument(documentId);
        return document ? document->session : nullptr;
    }

    ImageDocumentInfo ImageWorkspace::document(const QString& documentId) const
    {
        const Document* document = findDocument(documentId);
        return document ? info(*document) : ImageDocumentInfo{};
    }

    ImageDocumentInfo ImageWorkspace::documentForLayer(const QString& layerKey) const
    {
        const Document* document = findDocumentByLayerKey(layerKey);
        return document ? info(*document) : ImageDocumentInfo{};
    }

    QString ImageWorkspace::activeDocumentId() const
    {
        return m_activeDocumentId;
    }

    ImageFrame ImageWorkspace::currentFrame(const QString& documentId) const
    {
        const Document* document = findDocument(documentId);
        return document ? document->currentFrame : ImageFrame{};
    }

    bool ImageWorkspace::activateDocument(const QString& documentId)
    {
        Document* document = findDocument(documentId);
        if (!document)
        {
            return false;
        }
        setActiveDocument(documentId);
        m_core->imageSceneModel()->setVisibleLayers({document->activeLayerKey});
        return true;
    }

    void ImageWorkspace::setActiveDocument(const QString& documentId)
    {
        if (m_activeDocumentId == documentId || (!documentId.isEmpty() && !findDocument(documentId)))
        {
            return;
        }
        m_activeDocumentId = documentId;
        emit activeDocumentChanged(documentId);
    }

    bool ImageWorkspace::closeDocument(const QString& documentId)
    {
        Document* document = findDocument(documentId);
        if (!document)
        {
            return false;
        }
        removeDocument(documentId);
        return true;
    }

    quint64 ImageWorkspace::processDocument(const QString& documentId, bool completeStack)
    {
        Document* document = findDocument(documentId);
        if (!document)
        {
            return 0;
        }
        const quint64 requestId = completeStack
                                      ? m_core->requestRecordingSessionStackProcessing(
                                            document->session->capturePlan().experimentId,
                                            document->cameraId)
                                      : m_core->requestImageProcessing(document->currentFrame,
                                                                       document->id);
        if (requestId != 0)
        {
            m_processingRequests.insert(requestId, document->id);
        }
        return requestId;
    }

    bool ImageWorkspace::saveDocument(const QString& documentId,
                                      const ScopeOneCore::RecordingSaveOptions& options)
    {
        Document* document = findDocument(documentId);
        if (!document
            || !m_core->saveRecordingSessionCamera(
                document->session,
                document->cameraId,
                options,
                &m_core->imageSceneModel()->document()))
        {
            return false;
        }
        m_saveRequests.insert(document->session->capturePlan().experimentId
                                  + QLatin1Char('\n') + document->cameraId,
                              document->id);
        return true;
    }

    ImageWorkspace::Document* ImageWorkspace::findDocument(const QString& documentId) const
    {
        const QString id = documentId.trimmed().isEmpty() ? m_activeDocumentId
                                                          : documentId.trimmed();
        const auto it = std::find_if(m_documents.begin(), m_documents.end(),
                                     [&id](const auto& document)
                                     {
                                         return document->id == id;
                                     });
        return it == m_documents.end() ? nullptr : it->get();
    }

    ImageWorkspace::Document* ImageWorkspace::findDocumentByLayerKey(const QString& layerKey) const
    {
        const auto it = std::find_if(m_documents.cbegin(), m_documents.cend(),
                                     [&layerKey](const auto& document)
                                     {
                                         return document->activeLayerKey == layerKey;
                                     });
        return it == m_documents.cend() ? nullptr : it->get();
    }

    bool ImageWorkspace::requestFrame(Document& document, int frameIndex)
    {
        document.requestedFrameIndex = qBound(0, frameIndex, document.frameCount - 1);
        if (document.frameRequestId != 0)
        {
            return true;
        }
        document.frameRequestId = m_core->requestRecordingSessionFrame(
            document.session, document.cameraId, document.requestedFrameIndex);
        if (document.frameRequestId != 0)
        {
            m_frameRequests.insert(document.frameRequestId, document.id);
            return true;
        }
        return false;
    }

    void ImageWorkspace::removeDocument(const QString& documentId)
    {
        const auto it = std::find_if(m_documents.begin(), m_documents.end(),
                                     [&documentId](const auto& document)
                                     {
                                         return document->id == documentId;
                                     });
        if (it == m_documents.end())
        {
            return;
        }
        // The document leaves the list before its layers are removed, so that the removal of its
        // gallery layer does not find it again
        const std::unique_ptr<Document> document = std::move(*it);
        m_documents.erase(it);
        if (document->frameRequestId != 0)
        {
            m_frameRequests.remove(document->frameRequestId);
        }
        for (auto request = m_processingRequests.constBegin();
             request != m_processingRequests.constEnd(); ++request)
        {
            if (request.value() == documentId)
            {
                m_core->cancelProcessingRequest(request.key());
            }
        }
        m_core->removeStaticFrame(document->layerSourceId);
        for (const QString& channelSource : document->channelSourceIds)
        {
            m_core->removeStaticFrame(channelSource);
        }
        if (m_activeDocumentId == documentId)
        {
            m_activeDocumentId.clear();
            emit activeDocumentChanged(m_activeDocumentId);
        }
        emit documentsChanged();
    }
}
