#pragma once

#include "scopeone/ScopeOneCore.h"

#include <QJsonArray>
#include <QObject>
#include <memory>
#include <thread>

namespace scopeone::core::internal
{
    class HardwareRuntime;

    // Runs one skill at a time on its own thread. A skill is sequential code that observes frames
    // and moves stages through a context, which posts every Core call to Core's thread and waits.
    class SkillManager : public QObject
    {
        Q_OBJECT

    public:
        SkillManager(ScopeOneCore* core, HardwareRuntime* hardwareRuntime, QObject* parent = nullptr);

        static QJsonArray skills();
        // The caller checks that no other acquisition runs
        bool start(const QString& name, const QJsonObject& parameters, QString* errorMessage);
        void cancel();
        // Cancels the running skill and waits for its thread, before Core goes away
        void shutdown();
        bool isRunning() const
        {
            return m_status.state == ScopeOneCore::SkillState::Running;
        }
        ScopeOneCore::SkillStatus status() const { return m_status; }

    signals:
        void finished(const scopeone::core::ScopeOneCore::SkillStatus& status);

    public:
        // The state the skill thread waits on, defined with the skills
        struct Shared;

    private:
        ScopeOneCore* m_core{nullptr};
        HardwareRuntime* m_hardwareRuntime{nullptr};
        std::shared_ptr<Shared> m_shared;
        std::thread m_thread;
        QString m_cameraId;
        bool m_startedPreview{false};
        ScopeOneCore::SkillStatus m_status;
    };
}
