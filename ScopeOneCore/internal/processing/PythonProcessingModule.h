#pragma once

#include "internal/processing/ProcessingProvider.h"

#include <QHash>
#include <QStringList>

namespace scopeone::core::internal
{
    // Older scripts included the prefix in their ids. Their recipes and registrations must agree.
    inline QString pythonModuleId(const QString& id)
    {
        if (id == QStringLiteral("example.python.offset") || id == QStringLiteral("example.python.landing")
            || id == QStringLiteral("example.python.frequency_filter"))
        {
            return QStringLiteral("python.") + id.section(QLatin1Char('.'), -1);
        }
        return id.startsWith(QStringLiteral("python.")) ? id : QStringLiteral("python.") + id;
    }

    struct PythonScriptModule
    {
        QString scriptPath;
        // The id the script gives the module, without the provider's python.
        QString scriptId;
        ProcessingModuleDescriptor descriptor;
    };

    // The modules of the Python scripts the user added. Each module of a pipeline talks to its
    // own Python process, one frame at a time.
    class PythonProcessingProvider final : public ProcessingProvider
    {
    public:
        ProcessingProviderDescriptor descriptor() const override;
        QList<ProcessingModuleDescriptor> modules() const override;
        std::unique_ptr<ProcessingModule> create(const QString& moduleId) const override;

        // Reads the modules a script declares, with the id python.<id of the script>, and changes
        // nothing. Returns nothing and the error when the script cannot be read, declares no
        // module or a module id that another script has.
        QList<PythonScriptModule> readScript(const QString& scriptPath, QString& error) const;
        // Replaces the modules of the script with those readScript returned
        void setScript(const QString& scriptPath, const QList<PythonScriptModule>& modules);
        void removeScript(const QString& scriptPath);
        QStringList moduleIds(const QString& scriptPath) const;
        QString scriptOf(const QString& moduleId) const;

    private:
        QHash<QString, QList<std::shared_ptr<const PythonScriptModule>>> m_scripts;
    };
}
