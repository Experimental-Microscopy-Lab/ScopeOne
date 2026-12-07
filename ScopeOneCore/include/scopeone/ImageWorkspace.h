#pragma once

#include "scopeone/ScopeOneCore.h"
#include "scopeone/scopeone_core_export.h"

#include <QHash>
#include <QObject>
#include <QStringList>
#include <memory>
#include <vector>

namespace scopeone::core
{
    struct ImageDocumentInfo
    {
        QString id;
        QString title;
        QString sessionId;
        QString cameraId;
        int frameIndex{0};
        int frameCount{0};
        bool ready{false};
        bool active{false};
        QString layerKey;

        bool isValid() const { return !id.isEmpty(); }
    };

    // The open image documents. A document shows one camera of a recording session, one plane at a
    // time, as a gallery layer of the scene.
    class SCOPEONE_CORE_EXPORT ImageWorkspace : public QObject
    {
        Q_OBJECT

    public:
        explicit ImageWorkspace(ScopeOneCore* core, QObject* parent = nullptr);
        ~ImageWorkspace() override;

        QStringList openSession(const std::shared_ptr<RecordingSessionData>& session,
                                const QString& title = QString(),
                                const QString& cameraId = QString());
        QString openFrame(const ImageFrame& frame, const QString& title);
        QList<ImageDocumentInfo> documents() const;
        // An empty id names the active document
        ImageDocumentInfo document(const QString& documentId = QString()) const;
        // The document whose gallery layer this is
        ImageDocumentInfo documentForLayer(const QString& layerKey) const;
        QString activeDocumentId() const;
        // Makes the document the active one without changing the visible layers. An empty id
        // leaves no document active.
        void setActiveDocument(const QString& documentId);
        // Makes the document the active one and shows only its layer
        bool activateDocument(const QString& documentId);
        bool closeDocument(const QString& documentId);
        quint64 processDocument(const QString& documentId, bool completeStack);
        bool saveDocument(const QString& documentId, const ScopeOneCore::RecordingSaveOptions& options);
        // The session behind an image document, which holds all of its frames
        std::shared_ptr<RecordingSessionData> documentSession(const QString& documentId = QString()) const;
        ImageFrame currentFrame(const QString& documentId = QString()) const;

        void setLayerSliceIndex(const QString& layerKey, int sliceIndex);
        int layerSliceCount(const QString& layerKey) const;
        // How the slices of the image of a layer are arranged along the channel, Z and time axes
        StackShape layerStackShape(const QString& layerKey) const;
        void refreshStackShape(const QString& layerKey) { emit stackShapeChanged(layerKey); }
        // Whether the channels of the image of a layer are shown on top of each other
        bool isComposite(const QString& layerKey) const;
        void setComposite(const QString& layerKey, bool enabled);

    signals:
        // A document was added or removed, or showed its first frame
        void documentsChanged();
        void activeDocumentChanged(const QString& documentId);
        // A document shows another plane
        void documentFrameChanged(const QString& documentId);
        // The axes of the slices of a layer were changed
        void stackShapeChanged(const QString& layerKey);
        void documentProcessingProgress(quint64 requestId, qint64 completed, qint64 total);
        void documentProcessingFinished(quint64 requestId,
                                        const QString& outputDocumentId,
                                        const QString& errorMessage);
        void documentSaveFinished(const QString& documentId,
                                  bool success,
                                  const QString& message);
        void sessionAvailable(const std::shared_ptr<RecordingSessionData>& session,
                              const QString& title);

    private:
        struct Document;
        Document* findDocument(const QString& documentId) const;
        Document* findDocumentByLayerKey(const QString& layerKey) const;
        ImageDocumentInfo info(const Document& document) const;
        bool requestFrame(Document& document, int frameIndex);
        void removeDocument(const QString& documentId);
        void publishChannels(Document& document);
        void applySavedPresentation(Document& document);

        ScopeOneCore* m_core{nullptr};
        std::vector<std::unique_ptr<Document>> m_documents;
        QString m_activeDocumentId;
        QHash<quint64, QString> m_frameRequests;
        QHash<quint64, QString> m_processingRequests;
        QHash<QString, QString> m_saveRequests;
    };
}
