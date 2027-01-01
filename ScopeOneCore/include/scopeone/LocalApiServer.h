#pragma once

#include <QJsonObject>
#include <QObject>
#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <QThreadPool>
#include <functional>
#include <optional>

#include "scopeone/ScopeOneCore.h"
#include "scopeone/scopeone_core_export.h"

class QLocalServer;
class QLocalSocket;
class QTimer;

namespace scopeone::core
{
    class ImageSceneModel;

    // The Local API: answers framed JSON requests on a local socket, sends the events of Core to
    // the sockets subscribed to them and hands frames over in shared memory.
    class SCOPEONE_CORE_EXPORT LocalApiServer : public QObject
    {
        Q_OBJECT

    public:
        using ResponseCallback = std::function<void(QJsonObject)>;

        // What the clients of the socket may do. The operator sets it, no request changes it, and
        // the console of the window, where the operator types, is not bound by it. Observe reads and
        // shows; Acquire also runs the devices of the loaded configuration within its limits and
        // writes what it takes; Configure also changes the configuration and the processing.
        enum class Access
        {
            Observe,
            Acquire,
            Configure
        };

        explicit LocalApiServer(ScopeOneCore* core, QObject* parent = nullptr);
        ~LocalApiServer() override;

        void dispatchRequest(const QJsonObject& request, ResponseCallback callback);
        static std::optional<Access> accessFromName(const QString& name);
        static QString accessName(Access access);
        void setAccess(Access access);
        Access access() const { return m_access; }

    private:
        static bool intField(const QJsonObject& object, const QString& key, int& value);
        QJsonObject processRequest(const QJsonObject& request);
        void handleNewConnection();
        void handleSocketReadyRead(QLocalSocket* socket);
        void handleSocketDisconnected(QLocalSocket* socket);
        void restartWatchdog();
        void checkWatchdog();
        void registerClientStart(const QJsonObject& request, const QStringList& previewing);
        bool isLightOn(const ScopeOneCore::LightSource& source) const;
        QHash<QString, bool> requestedLights(const QJsonObject& request) const;
        void registerClientLights(const QHash<QString, bool>& before, const QHash<QString, bool>& after);
        void dropEndedStarts();
        bool clientStartsRun() const;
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
        ImageFrame requestedFrame(const QJsonObject& request, QString& layerKey, QString& errorMessage) const;
        void sendFramePreview(QJsonObject response, const ImageFrame& frame, int sidePx,
                              const ResponseCallback& finish);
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
        QLocalServer* m_server{nullptr};
        Access m_access{Access::Acquire};
        // Stops what a client started once no request came for the ScopeOneWatchdog seconds of the cfg
        QTimer* m_watchdog{nullptr};
        // What the clients started and the lights they switched on, which the watchdog stops
        QSet<QString> m_clientPreviews;
        QSet<QString> m_clientLights;
        QString m_clientExperimentId;
        bool m_clientOperation{false};
        bool m_clientMosaic{false};
        // The requests of each connection that wait for their answer
        QHash<QLocalSocket*, int> m_requestsInFlight;
        QHash<QLocalSocket*, QByteArray> m_readBuffers;
        // The events each subscribed socket receives
        QHash<QLocalSocket*, QSet<QString>> m_subscriptions;
        // The name each connection gave with identify, which the action log keeps as api:<name>
        QHash<QLocalSocket*, QString> m_clientNames;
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
