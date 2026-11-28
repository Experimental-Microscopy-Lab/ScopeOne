#include "MainWindow.h"
#include "ImageWorkspace.h"

#include "scopeone/ImageSceneModel.h"
#include "scopeone/ImageWorkspace.h"
#include "scopeone/LocalApiServer.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>

// The Local API requests that need the image windows and the live viewer of this window. Core
// sends them here and answers all others itself.
namespace scopeone::ui
{
    using scopeone::core::LocalApiServer;

    namespace
    {
        QJsonObject makeResponse(const QString& type, bool ok)
        {
            QJsonObject response;
            response.insert(QStringLiteral("type"), type);
            response.insert(QStringLiteral("ok"), ok);
            return response;
        }

        QJsonObject errorResponse(const QString& type, const QString& message)
        {
            QJsonObject response = makeResponse(type, false);
            response.insert(QStringLiteral("error"), message);
            return response;
        }

        QJsonObject imageDocumentToJson(const scopeone::core::ImageDocumentInfo& document)
        {
            QJsonObject object;
            object.insert(QStringLiteral("documentId"), document.id);
            object.insert(QStringLiteral("title"), document.title);
            object.insert(QStringLiteral("sessionId"), document.sessionId);
            object.insert(QStringLiteral("cameraId"), document.cameraId);
            object.insert(QStringLiteral("frameIndex"), document.frameIndex);
            object.insert(QStringLiteral("frameCount"), document.frameCount);
            object.insert(QStringLiteral("ready"), document.ready);
            object.insert(QStringLiteral("active"), document.active);
            return object;
        }

        QJsonArray imageDocumentsToJson(const QList<scopeone::core::ImageDocumentInfo>& documents)
        {
            QJsonArray array;
            for (const scopeone::core::ImageDocumentInfo& document : documents)
            {
                array.append(imageDocumentToJson(document));
            }
            return array;
        }

        QJsonObject particleMeasurementToJson(
            const scopeone::core::ScopeOneCore::ParticleMeasurement& particle)
        {
            QJsonObject bounds;
            bounds.insert(QStringLiteral("x"), particle.bounds.x());
            bounds.insert(QStringLiteral("y"), particle.bounds.y());
            bounds.insert(QStringLiteral("width"), particle.bounds.width());
            bounds.insert(QStringLiteral("height"), particle.bounds.height());
            QJsonObject centroid;
            centroid.insert(QStringLiteral("x"), particle.centroid.x());
            centroid.insert(QStringLiteral("y"), particle.centroid.y());
            QJsonObject object;
            object.insert(QStringLiteral("area"), particle.area);
            object.insert(QStringLiteral("bounds"), bounds);
            object.insert(QStringLiteral("centroid"), centroid);
            return object;
        }
    } // namespace

    void MainWindow::setupLocalApi()
    {
        m_localApiServer = new LocalApiServer(m_scopeonecore, this);
        LocalApiServer::View view;
        view.activeDocumentId = [this] { return m_scopeonecore->imageWorkspace()->activeDocumentId(); };
        m_localApiServer->setView(std::move(view));
        m_localApiServer->setViewRequestHandler(
            [this](const QJsonObject& request, const LocalApiServer::ResponseCallback& finish)
            {
                answerViewRequest(request, finish);
            });
    }

    void MainWindow::answerViewRequest(const QJsonObject& request,
                                       const std::function<void(QJsonObject)>& finish)
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        if (type == QStringLiteral("open_image_window"))
        {
            const QString sessionId = request.value(QStringLiteral("sessionId")).toString().trimmed();
            const auto session = m_scopeonecore->recordingSession(sessionId);
            if (!session)
            {
                finish(errorResponse(type, QStringLiteral("Unknown session")));
                return;
            }

            auto* context = new QObject(this);
            auto documentIds = std::make_shared<QStringList>();
            auto completed = std::make_shared<bool>(false);
            const auto respondWhenReady = [this, context, finish, type, documentIds, completed]()
            {
                if (*completed || documentIds->isEmpty())
                {
                    return;
                }
                for (const QString& documentId : *documentIds)
                {
                    const scopeone::core::ImageDocumentInfo document = m_scopeonecore->imageWorkspace()->document(documentId);
                    if (!document.isValid())
                    {
                        *completed = true;
                        finish(errorResponse(type, QStringLiteral("Image window closed before its first frame loaded")));
                        context->deleteLater();
                        return;
                    }
                    if (!document.ready)
                    {
                        return;
                    }
                }
                *completed = true;
                QJsonObject response = makeResponse(type, true);
                response.insert(QStringLiteral("documentIds"),
                                QJsonArray::fromStringList(*documentIds));
                response.insert(QStringLiteral("activeDocumentId"),
                                m_scopeonecore->imageWorkspace()->activeDocumentId());
                finish(std::move(response));
                context->deleteLater();
            };
            connect(m_scopeonecore->imageWorkspace(), &scopeone::core::ImageWorkspace::documentsChanged,
                    context, respondWhenReady);
            *documentIds = m_scopeonecore->imageWorkspace()->openSession(
                session,
                request.value(QStringLiteral("title")).toString(),
                request.value(QStringLiteral("cameraId")).toString());
            if (documentIds->isEmpty())
            {
                *completed = true;
                delete context;
                finish(errorResponse(type, QStringLiteral("Session has no matching image data")));
            }
            else
            {
                respondWhenReady();
            }
            return;
        }

        if (type == QStringLiteral("process_image_window"))
        {
            const QJsonValue completeStackValue = request.value(QStringLiteral("completeStack"));
            const scopeone::core::ImageDocumentInfo source = m_scopeonecore->imageWorkspace()->document(
                request.value(QStringLiteral("documentId")).toString());
            if (!source.isValid()
                || (!completeStackValue.isUndefined() && !completeStackValue.isBool()))
            {
                finish(errorResponse(type, source.isValid() ? QStringLiteral("completeStack must be a boolean")
                                                            : QStringLiteral("Unknown image window")));
                return;
            }

            auto* context = new QObject(this);
            auto operationId = std::make_shared<quint64>(0);
            connect(m_scopeonecore->imageWorkspace(), &scopeone::core::ImageWorkspace::documentProcessingFinished,
                    context,
                    [this, context, finish, type, operationId](
                        quint64 completedId,
                        const QString& outputDocumentId,
                        const QString& errorMessage)
                    {
                        if (completedId != *operationId)
                        {
                            return;
                        }
                        const bool success = errorMessage.isEmpty() && !outputDocumentId.isEmpty();
                        QJsonObject response = makeResponse(type, success);
                        if (success)
                        {
                            response.insert(QStringLiteral("document"),
                                            imageDocumentToJson(
                                                m_scopeonecore->imageWorkspace()->document(outputDocumentId)));
                        }
                        else
                        {
                            response.insert(QStringLiteral("error"),
                                            errorMessage.isEmpty()
                                                ? QStringLiteral("Image processing failed")
                                                : errorMessage);
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            *operationId = m_scopeonecore->imageWorkspace()->processDocument(
                source.id, completeStackValue.toBool(false));
            if (*operationId == 0)
            {
                delete context;
                finish(errorResponse(type, QStringLiteral("No image data or processing modules are available")));
            }
            return;
        }

        if (type == QStringLiteral("save_image_window"))
        {
            const scopeone::core::ImageDocumentInfo document = m_scopeonecore->imageWorkspace()->document(
                request.value(QStringLiteral("documentId")).toString());
            scopeone::core::ScopeOneCore::RecordingSaveOptions options;
            const QString saveError = LocalApiServer::saveOptionsFromRequest(request, options);
            if (!document.isValid() || !saveError.isEmpty())
            {
                finish(errorResponse(type, document.isValid() ? saveError : QStringLiteral("Unknown image window")));
                return;
            }

            auto* context = new QObject(this);
            connect(m_scopeonecore->imageWorkspace(), &scopeone::core::ImageWorkspace::documentSaveFinished,
                    context,
                    [context, finish, type, document](const QString& completedDocumentId,
                                                      bool success,
                                                      const QString& message)
                    {
                        if (completedDocumentId != document.id)
                        {
                            return;
                        }
                        QJsonObject response = makeResponse(type, success);
                        response.insert(QStringLiteral("documentId"), document.id);
                        if (success)
                        {
                            response.insert(QStringLiteral("message"), message);
                        }
                        else
                        {
                            response.insert(QStringLiteral("error"), message);
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            if (!m_scopeonecore->imageWorkspace()->saveDocument(document.id, options))
            {
                delete context;
                finish(errorResponse(type, QStringLiteral("Failed to start image window save")));
            }
            return;
        }

        if (type == QStringLiteral("detect_particles"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            int threshold = 0;
            int minArea = 0;
            int maxArea = 0;
            int maxParticles = 1000;
            const QJsonValue exportMaskValue = request.value(QStringLiteral("exportMask"));
            const QJsonValue publishMaskValue = request.value(QStringLiteral("publishMask"));
            const scopeone::core::ImageFrame frame = m_imageWorkspace->frameForLayer(layerKey);
            if (layerKey.isEmpty()
                || !LocalApiServer::intField(request, QStringLiteral("threshold"), threshold)
                || !LocalApiServer::intField(request, QStringLiteral("minArea"), minArea)
                || !LocalApiServer::intField(request, QStringLiteral("maxArea"), maxArea)
                || (request.contains(QStringLiteral("maxParticles"))
                    && !LocalApiServer::intField(request, QStringLiteral("maxParticles"), maxParticles))
                || threshold < 0
                || minArea <= 0
                || maxArea < minArea
                || maxParticles <= 0
                || maxParticles > 10000
                || (!exportMaskValue.isUndefined() && !exportMaskValue.isBool())
                || (!publishMaskValue.isUndefined() && !publishMaskValue.isBool())
                || !frame.isValid()
                || (!frame.isMono8() && !frame.isMono16()))
            {
                finish(errorResponse(type, QStringLiteral("Invalid particle detection request")));
                return;
            }
            threshold = qMin(threshold, frame.maxValue());
            const bool sourceWasLive = m_scopeonecore->imageWorkspace()->activeDocumentId().isEmpty();
            const QPointer<scopeone::core::ImageSceneModel> sourceScene = m_imageSceneModel;
            const quint64 analysisId = m_scopeonecore->detectParticles(
                frame, layerKey, threshold, minArea, maxArea, maxParticles);
            if (analysisId == 0)
            {
                finish(errorResponse(type, QStringLiteral("Failed to queue particle detection")));
                return;
            }

            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::particleDetectionFinished,
                    context,
                    [this, context, finish, type, analysisId, threshold, minArea, maxArea,
                     sourceWasLive, sourceScene,
                     publishMask = publishMaskValue.toBool(false),
                     exportMask = exportMaskValue.toBool(false)](
                        quint64 completedId,
                        const QString& resultLayerKey,
                        const scopeone::core::ScopeOneCore::ParticleDetectionResult& result,
                        const QString& errorMessage)
                    {
                        if (completedId != analysisId)
                        {
                            return;
                        }
                        if (!errorMessage.isEmpty())
                        {
                            finish(errorResponse(type, errorMessage));
                            context->deleteLater();
                            return;
                        }

                        QJsonArray particles;
                        for (const auto& particle : result.particles)
                        {
                            particles.append(particleMeasurementToJson(particle));
                        }
                        QJsonObject response = makeResponse(type, true);
                        response.insert(QStringLiteral("layerKey"), resultLayerKey);
                        response.insert(QStringLiteral("threshold"), threshold);
                        response.insert(QStringLiteral("minArea"), minArea);
                        response.insert(QStringLiteral("maxArea"), maxArea);
                        response.insert(QStringLiteral("particleCount"), particles.size());
                        response.insert(QStringLiteral("truncated"), result.truncated);
                        response.insert(QStringLiteral("particles"), particles);

                        if (publishMask)
                        {
                            if (!sourceWasLive)
                            {
                                const QString documentId = m_scopeonecore->imageWorkspace()->openFrame(
                                    result.mask, QStringLiteral("Particle Mask"));
                                if (documentId.isEmpty())
                                {
                                    response = makeResponse(type, false);
                                    response.insert(QStringLiteral("error"),
                                                    QStringLiteral("Failed to open particle mask"));
                                }
                                else
                                {
                                    response.insert(QStringLiteral("maskDocumentId"), documentId);
                                }
                            }
                            else if (!sourceScene)
                            {
                                response = makeResponse(type, false);
                                response.insert(QStringLiteral("error"),
                                                QStringLiteral("Source viewer was closed"));
                            }
                            else
                            {
                                const QString maskLayerId = QStringLiteral("particle_mask");
                                const auto publishedMask = m_scopeonecore->publishStaticFrame(
                                    maskLayerId, result.mask, QStringLiteral("Particle Mask"));
                                if (!publishedMask.isValid())
                                {
                                    response = makeResponse(type, false);
                                    response.insert(QStringLiteral("error"),
                                                    QStringLiteral("Failed to publish particle mask"));
                                }
                                else
                                {
                                    const QString maskLayerKey =
                                        scopeone::core::ScopeOneCore::staticLayerKey(maskLayerId);
                                    sourceScene->setLayerColormap(maskLayerKey, QStringLiteral("Magenta"));
                                    sourceScene->setLayerOpacityPercent(maskLayerKey, 70);
                                    sourceScene->setLayerBlending(maskLayerKey, QStringLiteral("Additive"));
                                    QStringList visibleLayers = sourceScene->visibleLayerIds();
                                    if (!visibleLayers.contains(resultLayerKey)) visibleLayers.append(resultLayerKey);
                                    if (!visibleLayers.contains(maskLayerKey)) visibleLayers.append(maskLayerKey);
                                    sourceScene->setVisibleLayers(visibleLayers);
                                    sourceScene->setLayerLayout(scopeone::core::ImageSceneModel::LayerLayout::Overlay);
                                    response.insert(QStringLiteral("maskLayerKey"), maskLayerKey);
                                }
                            }
                        }
                        if (response.value(QStringLiteral("ok")).toBool() && exportMask)
                        {
                            QString exportError;
                            QJsonObject mask;
                            if (!m_localApiServer->exportFrame(result.mask, mask, exportError))
                            {
                                response = makeResponse(type, false);
                                response.insert(QStringLiteral("error"),
                                                exportError.isEmpty()
                                                    ? QStringLiteral("Failed to export particle mask")
                                                    : exportError);
                            }
                            else
                            {
                                response.insert(QStringLiteral("mask"), mask);
                            }
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            return;
        }

        if (type == QStringLiteral("image_windows"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("activeDocumentId"),
                            m_scopeonecore->imageWorkspace()->activeDocumentId());
            response.insert(QStringLiteral("documents"),
                            imageDocumentsToJson(m_scopeonecore->imageWorkspace()->documents()));
            finish(response);
            return;
        }

        if (type == QStringLiteral("activate_image_window"))
        {
            const QString documentId = request.value(QStringLiteral("documentId")).toString();
            const bool ok = m_scopeonecore->imageWorkspace()->activateDocument(documentId);
            QJsonObject response = makeResponse(type, ok);
            if (ok)
            {
                response.insert(QStringLiteral("document"),
                                imageDocumentToJson(m_scopeonecore->imageWorkspace()->document(documentId)));
            }
            else
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Unknown image window"));
            }
            finish(response);
            return;
        }

        if (type == QStringLiteral("close_image_window"))
        {
            const bool ok = m_scopeonecore->imageWorkspace()->closeDocument(
                request.value(QStringLiteral("documentId")).toString());
            finish(ok ? makeResponse(type, true) : errorResponse(type, QStringLiteral("Unknown image window")));
            return;
        }
    }
} // namespace scopeone::ui
