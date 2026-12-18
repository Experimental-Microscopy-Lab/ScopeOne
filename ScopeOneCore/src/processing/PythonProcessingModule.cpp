#include "internal/processing/PythonProcessingModule.h"
#include "scopeone/Log.h"

#include "internal/DriverHostProtocol.h"
#include "internal/processing/ProcessingModuleRegistry.h"

#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCoreApplication>
#include <QProcess>
#include <QSettings>
#include <QSharedMemory>
#include <QThread>

#include <atomic>
#include <cstring>
#include <memory>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#ifndef Q_OS_WIN
// The macOS SDK declares shm_unlink only outside strict POSIX mode, so it is declared here as the
// SDK does. sem_unlink is declared here too: on the case-insensitive macOS file system,
// <semaphore.h> found MMCore's Semaphore.h on the include path instead of the system header
extern "C" int shm_unlink(const char* name);
extern "C" int sem_unlink(const char* name);
#endif

namespace scopeone::core::internal
{
    namespace
    {
        // SCOPEONE_PYTHON, else the interpreter of the Settings dialog, picks the interpreter,
        // which needs numpy and the scopeone package
        QString pythonExecutable()
        {
            const QString configured = qEnvironmentVariable("SCOPEONE_PYTHON");
            if (!configured.isEmpty())
            {
                return configured;
            }
            const QString selected = QSettings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"))
                                         .value(QStringLiteral("Python/Interpreter")).toString();
            if (!selected.isEmpty())
            {
                return selected;
            }
#ifdef Q_OS_WIN
            return QStringLiteral("python");
#else
            return QStringLiteral("python3");
#endif
        }

        QStringList workerArguments(const QString& command, const QString& scriptPath)
        {
            return {QStringLiteral("-m"), QStringLiteral("scopeone.processing"), command, scriptPath};
        }

        ProcessingParameterDescriptor parameterFrom(const QJsonObject& object)
        {
            static const QHash<QString, ProcessingParameterType> types{
                {QStringLiteral("int"), ProcessingParameterType::Integer},
                {QStringLiteral("real"), ProcessingParameterType::Real},
                {QStringLiteral("bool"), ProcessingParameterType::Boolean},
                {QStringLiteral("choice"), ProcessingParameterType::Choice}};
            ProcessingParameterDescriptor parameter;
            parameter.key = object.value(QStringLiteral("key")).toString();
            parameter.name = object.value(QStringLiteral("name")).toString();
            parameter.type = types.value(object.value(QStringLiteral("type")).toString());
            parameter.defaultValue = object.value(QStringLiteral("default")).toVariant();
            parameter.minimum = object.value(QStringLiteral("minimum")).toVariant();
            parameter.maximum = object.value(QStringLiteral("maximum")).toVariant();
            parameter.step = object.value(QStringLiteral("step")).toVariant();
            parameter.decimals = object.value(QStringLiteral("decimals")).toInt();
            for (const QJsonValue& choice : object.value(QStringLiteral("choices")).toArray())
            {
                parameter.choices.append({choice[QStringLiteral("name")].toString(),
                                          choice[QStringLiteral("value")].toVariant()});
            }
            return parameter;
        }

        // The modules a script declares, as `python -m scopeone.processing describe` lists them
        QList<PythonScriptModule> describeScript(const QString& scriptPath, QString& error)
        {
            QProcess process;
            process.start(pythonExecutable(), workerArguments(QStringLiteral("describe"), scriptPath));
            if (!process.waitForStarted())
            {
                error = QStringLiteral("cannot start %1").arg(pythonExecutable());
                return {};
            }
            if (!process.waitForFinished(30000))
            {
                process.kill();
                process.waitForFinished();
                error = QStringLiteral("describe timed out");
                return {};
            }
            if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
            {
                // A failure without stderr output left the error empty, so the script was skipped silently
                error = QString::fromUtf8(process.readAllStandardError()).trimmed();
                if (error.isEmpty())
                {
                    error = process.exitStatus() != QProcess::NormalExit
                                ? QStringLiteral("describe crashed")
                                : QStringLiteral("describe exited with code %1").arg(process.exitCode());
                }
                return {};
            }

            QList<PythonScriptModule> modules;
            for (const QJsonValue& value : QJsonDocument::fromJson(process.readAllStandardOutput()).array())
            {
                const QJsonObject object = value.toObject();
                PythonScriptModule module;
                module.scriptPath = scriptPath;
                module.scriptId = object.value(QStringLiteral("id")).toString();
                module.descriptor.id = QStringLiteral("python.") + module.scriptId;
                module.descriptor.name = object.value(QStringLiteral("name")).toString();
                for (const QJsonValue& parameter : object.value(QStringLiteral("parameters")).toArray())
                {
                    module.descriptor.parameters.append(parameterFrom(parameter.toObject()));
                }
                modules.append(module);
            }
            return modules;
        }

        // One module of a pipeline. The pipeline calls process from changing pool threads, so the
        // Python process lives on a thread of its own and every frame is handed to that thread.
        class PythonProcessingModule final : public ProcessingModule
        {
        public:
            explicit PythonProcessingModule(std::shared_ptr<const PythonScriptModule> script)
                : m_script(std::move(script))
            {
                for (const ProcessingParameterDescriptor& parameter : m_script->descriptor.parameters)
                {
                    m_parameters.insert(parameter.key, parameter.defaultValue);
                }
            }

            ~PythonProcessingModule() override
            {
                if (m_thread)
                {
                    QMetaObject::invokeMethod(m_threadContext.get(), [this]() { stopProcess(); },
                                              Qt::BlockingQueuedConnection);
                    m_thread->quit();
                    m_thread->wait();
                }
                releaseFrames();
            }

            QString id() const override { return m_script->descriptor.id; }
            QString name() const override { return m_script->descriptor.name; }
            QVariantMap parameters() const override { return m_parameters; }

            void setParameters(const QVariantMap& parameters) override
            {
                for (auto it = parameters.constBegin(); it != parameters.constEnd(); ++it)
                {
                    m_parameters.insert(it.key(), it.value());
                }
            }

            std::unique_ptr<ProcessingModule> createRuntime() const override
            {
                auto runtime = std::make_unique<PythonProcessingModule>(m_script);
                runtime->setParameters(m_parameters);
                return runtime;
            }

            ProcessingResult process(const ImageFrame& frame, int) override
            {
                if (!m_thread)
                {
                    m_thread = std::make_unique<QThread>();
                    m_threadContext = std::make_unique<QObject>();
                    m_threadContext->moveToThread(m_thread.get());
                    m_thread->start();
                }
                ProcessingResult result;
                QMetaObject::invokeMethod(m_threadContext.get(), [&]() { result = exchange(frame); },
                                          Qt::BlockingQueuedConnection);
                return result;
            }

        private:
            ProcessingResult failure(const QString& message)
            {
                const QString log = m_process ? QString::fromUtf8(m_process->readAllStandardError()) : QString();
                stopProcess();
                return ProcessingResult(ImageFrame{}, log.isEmpty() ? message : message + QLatin1Char('\n') + log);
            }

            // Deleting a running QProcess killed the worker and warned "Destroyed while process is
            // still running", so the worker is let go first: it returns when its input closes
            void stopProcess()
            {
                if (!m_process)
                {
                    return;
                }
                m_process->closeWriteChannel();
                if (!m_process->waitForFinished(1000))
                {
                    m_process->kill();
                    m_process->waitForFinished();
                }
                m_process.reset();
            }

            // Qt leaves a POSIX memory and the semaphore of its name in place when the creator
            // detaches, so both are removed here
            void releaseFrames()
            {
                if (!m_frames)
                {
                    return;
                }
#ifndef Q_OS_WIN
                const QByteArray name = m_frames->nativeIpcKey().nativeKey().toLocal8Bit();
#endif
                m_frames.reset();
                m_frameCapacity = 0;
#ifndef Q_OS_WIN
                ::shm_unlink(name.constData());
                ::sem_unlink(name.constData());
#endif
            }

            // The memory the frame goes to Python in and the result comes back in. It holds twice
            // the frame, so that a module may return a 16-bit result of an 8-bit frame. Python maps
            // the size asked for here, as size() on Windows is rounded up to whole pages.
            bool reserveFrames(qsizetype frameBytes)
            {
                if (m_frames && m_frameCapacity >= 2 * frameBytes)
                {
                    return true;
                }
                releaseFrames();
                static std::atomic<quint64> counter{0};
                const QString key = QStringLiteral("so.py.%1.%2")
                                        .arg(QCoreApplication::applicationPid())
                                        .arg(counter++);
                m_frames = std::make_unique<QSharedMemory>(driverhost::sharedMemoryNativeKey(key));
                if (!m_frames->create(2 * frameBytes))
                {
                    m_frames.reset();
                    return false;
                }
                m_frameCapacity = 2 * frameBytes;
                return true;
            }

            // Sends one frame and reads the frame that comes back, on the module's own thread. The
            // pipe carries only the JSON lines, and the pixels go through shared memory.
            ProcessingResult exchange(const ImageFrame& frame)
            {
                if (!m_process)
                {
                    m_process = std::make_unique<QProcess>();
                    // In its own process group, so Ctrl+C in the terminal does not end the worker under a
                    // running recording before ScopeOne shuts down
#ifdef Q_OS_WIN
                    m_process->setCreateProcessArgumentsModifier(
                        [](QProcess::CreateProcessArguments* arguments) { arguments->flags |= CREATE_NEW_PROCESS_GROUP; });
#else
                    m_process->setChildProcessModifier([]() { ::setpgid(0, 0); });
#endif
                    m_process->start(pythonExecutable(),
                                     workerArguments(QStringLiteral("serve"), m_script->scriptPath));
                    if (!m_process->waitForStarted(10000))
                    {
                        return failure(QStringLiteral("Could not start %1").arg(pythonExecutable()));
                    }
                }

                if (!reserveFrames(frame.bytes.size()))
                {
                    return failure(QStringLiteral("Could not create the shared memory of Python module %1").arg(id()));
                }
                std::memcpy(m_frames->data(), frame.bytes.constData(), frame.bytes.size());

                const QJsonObject request{
                    {QStringLiteral("module"), m_script->scriptId},
                    {QStringLiteral("width"), frame.width},
                    {QStringLiteral("height"), frame.height},
                    {QStringLiteral("stride"), frame.stride},
                    {QStringLiteral("format"), frame.isMono16() ? QStringLiteral("mono16") : QStringLiteral("mono8")},
                    {QStringLiteral("bits"), frame.isMono16() ? frame.bitsPerSample : 8},
                    {QStringLiteral("parameters"), QJsonObject::fromVariantMap(m_parameters)},
                    {QStringLiteral("mapping"), m_frames->nativeIpcKey().nativeKey()},
                    {QStringLiteral("capacity"), static_cast<qint64>(m_frameCapacity)}};
                m_process->write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');

                while (!m_process->canReadLine())
                {
                    if (!m_process->waitForReadyRead(30000))
                    {
                        return failure(QStringLiteral("Python module %1 stopped answering").arg(id()));
                    }
                }
                QJsonParseError parseError;
                const QJsonDocument document = QJsonDocument::fromJson(m_process->readLine(), &parseError);
                const QByteArray printed = m_process->readAllStandardError();
                if (!printed.isEmpty())
                {
                    Log::write(QStringLiteral("INFO"), QStringLiteral("python:%1").arg(id()),
                               QString::fromUtf8(printed).trimmed());
                }
                // A line that is not a reply means the stream is out of step, and failure stops the
                // process so that the next frame starts a new one
                if (parseError.error != QJsonParseError::NoError || !document.isObject())
                {
                    return failure(QStringLiteral("Python module %1 sent an invalid reply").arg(id()));
                }
                const QJsonObject reply = document.object();
                if (reply.contains(QStringLiteral("error")))
                {
                    return ProcessingResult(ImageFrame{}, reply.value(QStringLiteral("error")).toString());
                }

                const QString format = reply.value(QStringLiteral("format")).toString();
                const bool mono16 = format == QStringLiteral("mono16");
                const qint64 width = reply.value(QStringLiteral("width")).toInteger();
                const qint64 height = reply.value(QStringLiteral("height")).toInteger();
                const qint64 byteCount = reply.value(QStringLiteral("bytes")).toInteger();
                if ((!mono16 && format != QStringLiteral("mono8")) || width <= 0 || height <= 0
                    || width > m_frameCapacity || height > m_frameCapacity
                    || byteCount != width * height * (mono16 ? 2 : 1) || byteCount > m_frameCapacity)
                {
                    return failure(QStringLiteral("Python module %1 sent an invalid reply").arg(id()));
                }
                ImageFrame output = frame;
                output.pixelFormat = mono16 ? ImagePixelFormat::Mono16 : ImagePixelFormat::Mono8;
                output.bitsPerSample = mono16 ? (frame.isMono16() ? frame.bitsPerSample : 16) : 8;
                output.width = static_cast<int>(width);
                output.height = static_cast<int>(height);
                output.stride = output.width * (mono16 ? 2 : 1);
                output.bytes = QByteArray(static_cast<const char*>(m_frames->constData()), byteCount);
                ProcessingResult result(std::move(output));
                result.measurements = reply.value(QStringLiteral("measurements")).toArray().toVariantList();
                return result;
            }

            std::shared_ptr<const PythonScriptModule> m_script;
            QVariantMap m_parameters;
            std::unique_ptr<QThread> m_thread;
            std::unique_ptr<QObject> m_threadContext;
            std::unique_ptr<QProcess> m_process;
            std::unique_ptr<QSharedMemory> m_frames;
            qsizetype m_frameCapacity = 0;
        };
    }

    ProcessingProviderDescriptor PythonProcessingProvider::descriptor() const
    {
        // A missing interpreter shows when a script is read, so the provider itself is always there
        return {QStringLiteral("python"), QStringLiteral("Python"), {}};
    }

    QList<ProcessingModuleDescriptor> PythonProcessingProvider::modules() const
    {
        QList<ProcessingModuleDescriptor> result;
        for (const auto& modules : m_scripts)
        {
            for (const auto& module : modules)
            {
                result.append(module->descriptor);
            }
        }
        return result;
    }

    std::unique_ptr<ProcessingModule> PythonProcessingProvider::create(const QString& moduleId) const
    {
        for (const auto& modules : m_scripts)
        {
            for (const auto& module : modules)
            {
                if (module->descriptor.id == moduleId)
                {
                    return std::make_unique<PythonProcessingModule>(module);
                }
            }
        }
        return {};
    }

    QList<PythonScriptModule> PythonProcessingProvider::readScript(const QString& scriptPath,
                                                                   QString& error) const
    {
        const QList<PythonScriptModule> modules = describeScript(scriptPath, error);
        if (!error.isEmpty())
        {
            return {};
        }
        if (modules.isEmpty())
        {
            error = QStringLiteral("the script declares no processing module");
            return {};
        }
        QStringList ids;
        for (const PythonScriptModule& module : modules)
        {
            const QString owner = scriptOf(module.descriptor.id);
            if (!validProcessingModuleDescriptor(module.descriptor) || ids.contains(module.descriptor.id)
                || (!owner.isEmpty() && owner != scriptPath))
            {
                error = QStringLiteral("invalid or taken processing module id %1").arg(module.descriptor.id);
                return {};
            }
            ids.append(module.descriptor.id);
        }
        return modules;
    }

    void PythonProcessingProvider::setScript(const QString& scriptPath,
                                             const QList<PythonScriptModule>& modules)
    {
        QList<std::shared_ptr<const PythonScriptModule>> shared;
        for (const PythonScriptModule& module : modules)
        {
            shared.append(std::make_shared<const PythonScriptModule>(module));
        }
        m_scripts.insert(scriptPath, shared);
    }

    void PythonProcessingProvider::removeScript(const QString& scriptPath)
    {
        m_scripts.remove(scriptPath);
    }

    QStringList PythonProcessingProvider::moduleIds(const QString& scriptPath) const
    {
        QStringList ids;
        for (const auto& module : m_scripts.value(scriptPath))
        {
            ids.append(module->descriptor.id);
        }
        return ids;
    }

    QString PythonProcessingProvider::scriptOf(const QString& moduleId) const
    {
        for (auto it = m_scripts.constBegin(); it != m_scripts.constEnd(); ++it)
        {
            for (const auto& module : it.value())
            {
                if (module->descriptor.id == moduleId)
                {
                    return it.key();
                }
            }
        }
        return {};
    }
}
