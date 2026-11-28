#pragma once

#include <QJsonObject>
#include <QObject>
#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <QThreadPool>
#include <functional>

#include "scopeone/ScopeOneCore.h"
#include "scopeone/scopeone_core_export.h"

class QLocalServer;
class QLocalSocket;

namespace scopeone::core
{
    class ImageSceneModel;

    // The Local API: answers framed JSON requests on a local socket, sends the events of Core to
    // the sockets subscribed to them and hands frames over in shared memory. The requests that
    // need the image windows of the app go to the view request handler the app sets.
    class SCOPEONE_CORE_EXPORT LocalApiServer : public QObject
    {
        Q_OBJECT

    public:
        using ResponseCallback = std::function<void(QJsonObject)>;
        // Answers one request, at once or later, through finish
        using RequestHandler = std::function<void(const QJsonObject& request, const ResponseCallback& finish)>;

        // What the frontend shows, which status, state_snapshot and list_layers report. It is
        // empty without a frontend.
        struct View
        {
            std::function<QString()> activeDocumentId = [] { return QString(); };
            std::function<QString()> layerLayout = [] { return QString(); };
            std::function<QString(const QString& layerKey)> layerInfo = [](const QString&) { return QString(); };
        };

        explicit LocalApiServer(ScopeOneCore* core, QObject* parent = nullptr);
        ~LocalApiServer() override;

        void dispatchRequest(const QJsonObject& request, ResponseCallback callback);
        void setViewRequestHandler(RequestHandler handler);
        void setView(View view);

        // Writes one frame to the shared frame mapping and adds the mapping fields to response
        bool exportFrame(const ImageFrame& frame, QJsonObject& response, QString& errorMessage);

        static bool intField(const QJsonObject& object, const QString& key, int& value);
        // Fills the save options of a request, or returns why they are invalid
        static QString saveOptionsFromRequest(const QJsonObject& request,
                                              ScopeOneCore::RecordingSaveOptions& options);

    private:
        QJsonObject processRequest(const QJsonObject& request);
        void handleNewConnection();
        void handleSocketReadyRead(QLocalSocket* socket);
        void handleSocketDisconnected(QLocalSocket* socket);
        void sendResponse(QLocalSocket* socket, const QJsonObject& response);
        void logRequest(const QString& origin, const QJsonObject& request, const QJsonObject& response);
        QJsonObject updateSubscription(QLocalSocket* socket, const QJsonObject& request);
        QJsonObject setHooks(QLocalSocket* socket, const QJsonObject& request);
        QJsonObject replyHook(QLocalSocket* socket, const QJsonObject& request);
        bool hasSubscriber(const QString& event) const;
        void publishEvent(const QString& event, const QJsonObject& data);
        void publishMeasurement(const QString& cameraId,
                                const QString& moduleId,
                                qint64 frameIndex,
                                const QVariantList& measurements);
        void sendRequestResponse(QLocalSocket* socket,
                                 QJsonObject response,
                                 const QJsonValue& requestId);
        bool processAsyncRequest(const QJsonObject& request, const ResponseCallback& finish);
        ExperimentDocument createExperimentDocument();
        QJsonObject experimentStatusResponse(const QString& type,
                                             const QString& experimentId) const;
        bool exportFrameToSharedMemory(const ImageFrame& frame,
                                       ImageFrame& exportedFrame,
                                       QString& errorMessage);
        bool importFrameFromSharedMemory(const QString& cameraId,
                                         ImageFrame& frame,
                                         QString& errorMessage);

        ScopeOneCore* m_scopeonecore{nullptr};
        ImageSceneModel* m_sceneModel{nullptr};
        View m_view;
        RequestHandler m_viewRequestHandler;
        QLocalServer* m_server{nullptr};
        QHash<QLocalSocket*, QByteArray> m_readBuffers;
        // The events each subscribed socket receives
        QHash<QLocalSocket*, QSet<QString>> m_subscriptions;
        // The socket that set the hooks and receives their requests
        QLocalSocket* m_hookOwner{nullptr};
        QString m_configPath;
        QJsonObject m_lastPreviewState;
        QThreadPool m_taskPool;
        QString m_frameMappingCameraId;

        void* m_frameMappingHandle{nullptr};
        uchar* m_frameMappingView{nullptr};
        int m_frameShmFd{-1};
    };
} // namespace scopeone::core
