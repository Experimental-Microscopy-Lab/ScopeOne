#pragma once

#include "scopeone/ScopeOneCore.h"

#include <QObject>
#include <memory>
#include <thread>

namespace scopeone::core::internal
{
    class HardwareRuntime;

    // Runs one operation at a time on its own thread. An operation is sequential code that observes frames
    // and moves stages through a context, which posts every Core call to Core's thread and waits.
    class OperationManager : public QObject
    {
        Q_OBJECT

    public:
        OperationManager(ScopeOneCore* core, HardwareRuntime* hardwareRuntime, QObject* parent = nullptr);

        // The caller checks that no other acquisition runs
        bool start(const QString& name, const QJsonObject& parameters, QString* errorMessage);
        void cancel();
        // Cancels the running operation and waits for its thread, before Core goes away
        void shutdown();
        bool isRunning() const
        {
            return m_status.state == ScopeOneCore::OperationState::Running;
        }
        ScopeOneCore::OperationStatus status() const;

    signals:
        void finished(const scopeone::core::ScopeOneCore::OperationStatus& status);

    public:
        // The state the operation thread waits on, defined with the operations
        struct Shared;

    private:
        ScopeOneCore* m_core{nullptr};
        HardwareRuntime* m_hardwareRuntime{nullptr};
        std::shared_ptr<Shared> m_shared;
        std::thread m_thread;
        QString m_cameraId;
        bool m_startedPreview{false};
        ScopeOneCore::OperationStatus m_status;
    };
}
