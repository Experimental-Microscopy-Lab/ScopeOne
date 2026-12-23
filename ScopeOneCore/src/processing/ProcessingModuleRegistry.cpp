#include "internal/processing/ProcessingModuleRegistry.h"

#include <QSet>

#include <algorithm>
#include <iterator>

namespace scopeone::core::internal
{
    namespace
    {
        // Function-local lists, so the registrations of other source files can add to them during
        // static initialization in any order
        std::vector<BuiltInProcessingProvider>& builtInProviders()
        {
            static std::vector<BuiltInProcessingProvider> list;
            return list;
        }

        std::vector<BuiltInProcessingModule>& builtInModules()
        {
            static std::vector<BuiltInProcessingModule> list;
            return list;
        }

        struct Implementation
        {
            ProcessingDevice device;
            std::unique_ptr<ProcessingModule> (*create)();
        };

        QString deviceName(ProcessingDevice device)
        {
            return device == ProcessingDevice::GPU ? QStringLiteral("GPU") : QStringLiteral("CPU");
        }

        // A module with implementations on more than one device. It runs the implementation the
        // parameter device picks and keeps the other parameters when the device changes.
        class DeviceModule final : public ProcessingModule
        {
        public:
            DeviceModule(QString id, QString name, QList<Implementation> implementations)
                : m_id(std::move(id)), m_name(std::move(name)), m_implementations(std::move(implementations))
            {
                select(static_cast<int>(m_implementations.first().device));
                m_parameters = m_module->parameters();
            }

            QString id() const override { return m_id; }
            QString name() const override { return m_name; }

            QVariantMap parameters() const override
            {
                // Saving just the active implementation lost CPU options such as FFT on the GPU.
                QVariantMap result = m_parameters;
                if (m_module)
                {
                    result.insert(m_module->parameters());
                }
                result.insert(QStringLiteral("device"), m_device);
                return result;
            }

            void setParameters(const QVariantMap& parameters) override
            {
                QVariantMap rest = parameters;
                rest.remove(QStringLiteral("device"));
                for (auto it = rest.constBegin(); it != rest.constEnd(); ++it)
                {
                    if (m_parameters.contains(it.key()))
                    {
                        m_parameters.insert(it.key(), it.value());
                    }
                }
                if (parameters.contains(QStringLiteral("device"))
                    && parameters.value(QStringLiteral("device")).toInt() != m_device)
                {
                    select(parameters.value(QStringLiteral("device")).toInt());
                }
                else if (m_module)
                {
                    m_module->setParameters(rest);
                }
            }

            std::unique_ptr<ProcessingModule> createRuntime() const override
            {
                auto runtime = std::make_unique<DeviceModule>(m_id, m_name, m_implementations);
                runtime->m_device = m_device;
                runtime->m_parameters = m_parameters;
                runtime->m_module = m_module ? m_module->createRuntime() : nullptr;
                return runtime;
            }

            bool resetState() override { return m_module && m_module->resetState(); }

            ProcessingResult process(const ImageFrame& frame, int processingBitDepth) override
            {
                return m_module ? m_module->process(frame, processingBitDepth) : unavailable();
            }

            ProcessingResult processValue(const ProcessingValue& input, int processingBitDepth) override
            {
                return m_module ? m_module->processValue(input, processingBitDepth) : unavailable();
            }

        private:
            // A recipe may name a device this computer does not have; the step then reports it
            void select(int device)
            {
                m_device = device;
                m_module.reset();
                for (const Implementation& implementation : m_implementations)
                {
                    if (static_cast<int>(implementation.device) == device)
                    {
                        m_module = implementation.create();
                        m_module->setParameters(m_parameters);
                    }
                }
            }

            ProcessingResult unavailable() const
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("%1 cannot run on %2 on this computer")
                                                          .arg(m_name, deviceName(static_cast<ProcessingDevice>(m_device))));
            }

            QString m_id;
            QString m_name;
            QList<Implementation> m_implementations;
            int m_device{0};
            QVariantMap m_parameters;
            std::unique_ptr<ProcessingModule> m_module;
        };

        class BuiltInProvider final : public ProcessingProvider
        {
        public:
            explicit BuiltInProvider(const BuiltInProcessingProvider& provider)
                : m_descriptor{provider.id, provider.name, provider.unavailableReason()}
            {
                for (const BuiltInProcessingModule& module : builtInModules())
                {
                    if (module.providerId != provider.id)
                    {
                        continue;
                    }
                    const ProcessingModuleDescriptor descriptor = module.describe();
                    // Builds are Release, where Q_ASSERT does nothing, so a wrong module stops Core
                    // at start up and shows itself to whoever added it
                    if (!validProcessingModuleDescriptor(descriptor)
                        || !descriptor.id.startsWith(provider.id + QLatin1Char('.')))
                    {
                        qFatal("Processing module %s has an invalid descriptor or an id that does not "
                               "start with its provider", qPrintable(descriptor.id));
                    }
                    auto entry = std::find_if(m_modules.begin(), m_modules.end(),
                                              [&descriptor](const Entry& e) { return e.descriptor.id == descriptor.id; });
                    if (entry == m_modules.end())
                    {
                        m_modules.append({descriptor, {}, false});
                        entry = std::prev(m_modules.end());
                    }
                    else
                    {
                        // A parameter that only one implementation has is shown for all of them
                        for (const ProcessingParameterDescriptor& parameter : descriptor.parameters)
                        {
                            if (std::none_of(entry->descriptor.parameters.begin(), entry->descriptor.parameters.end(),
                                             [&parameter](const ProcessingParameterDescriptor& p) { return p.key == parameter.key; }))
                            {
                                entry->descriptor.parameters.append(parameter);
                            }
                        }
                    }
                    if (std::any_of(entry->implementations.begin(), entry->implementations.end(),
                                    [&module](const Implementation& i) { return i.device == module.device; }))
                    {
                        qFatal("Processing module %s is registered twice on one device", qPrintable(descriptor.id));
                    }
                    // An explicit CPU registration keeps Device in recipes even in builds without CUDA.
                    entry->selectable = module.device != ProcessingDevice::Fixed;
                    if (!module.available || module.available())
                    {
                        entry->implementations.append({module.device, module.create});
                    }
                }
                for (Entry& entry : m_modules)
                {
                    std::sort(entry.implementations.begin(), entry.implementations.end(),
                              [](const Implementation& a, const Implementation& b) { return a.device < b.device; });
                    // A module with a device choice says where it runs, even when this computer
                    // has only one of its devices
                    if (entry.selectable && !entry.implementations.isEmpty())
                    {
                        ProcessingParameterDescriptor device{QStringLiteral("device"), QStringLiteral("Device"),
                                                             ProcessingParameterType::Choice,
                                                             static_cast<int>(entry.implementations.first().device)};
                        for (const Implementation& implementation : entry.implementations)
                        {
                            device.choices.append({deviceName(implementation.device), static_cast<int>(implementation.device)});
                        }
                        entry.descriptor.parameters.prepend(device);
                    }
                }
                m_modules.removeIf([](const Entry& entry) { return entry.implementations.isEmpty(); });
            }

            ProcessingProviderDescriptor descriptor() const override { return m_descriptor; }

            QList<ProcessingModuleDescriptor> modules() const override
            {
                QList<ProcessingModuleDescriptor> result;
                result.reserve(m_modules.size());
                for (const Entry& entry : m_modules)
                {
                    result.append(entry.descriptor);
                }
                return result;
            }

            std::unique_ptr<ProcessingModule> create(const QString& moduleId) const override
            {
                for (const Entry& entry : m_modules)
                {
                    if (entry.descriptor.id != moduleId)
                    {
                        continue;
                    }
                    if (!entry.selectable)
                    {
                        return entry.implementations.first().create();
                    }
                    return std::make_unique<DeviceModule>(entry.descriptor.id, entry.descriptor.name,
                                                          entry.implementations);
                }
                return {};
            }

        private:
            struct Entry
            {
                ProcessingModuleDescriptor descriptor;
                QList<Implementation> implementations;
                bool selectable{false};
            };

            ProcessingProviderDescriptor m_descriptor;
            QList<Entry> m_modules;
        };
    }

    namespace
    {
        QString alwaysAvailable() { return {}; }

        // The providers that need nothing from the computer: OpenCV, linked into Core, and
        // ScopeOne's own algorithms
        [[maybe_unused]] const bool providersRegistered =
            addBuiltInProcessingProvider({QStringLiteral("opencv"), QStringLiteral("OpenCV"), alwaysAvailable})
            && addBuiltInProcessingProvider({QStringLiteral("scopeone"), QStringLiteral("ScopeOne"), alwaysAvailable});
    }

    bool validProcessingModuleDescriptor(const ProcessingModuleDescriptor& descriptor)
    {
        QSet<QString> parameterKeys;
        for (const ProcessingParameterDescriptor& parameter : descriptor.parameters)
        {
            const QString key = parameter.key.trimmed();
            if (key.isEmpty()
                || parameter.name.trimmed().isEmpty()
                || parameterKeys.contains(key))
            {
                return false;
            }
            parameterKeys.insert(key);
        }
        return !descriptor.id.trimmed().isEmpty()
               && !descriptor.name.trimmed().isEmpty();
    }

    bool addBuiltInProcessingProvider(const BuiltInProcessingProvider& provider)
    {
        builtInProviders().push_back(provider);
        return true;
    }

    bool addBuiltInProcessingModule(const BuiltInProcessingModule& module)
    {
        builtInModules().push_back(module);
        return true;
    }

    ProcessingModuleRegistry::ProcessingModuleRegistry()
    {
        for (const BuiltInProcessingProvider& provider : builtInProviders())
        {
            m_providers.push_back(std::make_unique<BuiltInProvider>(provider));
        }
        for (const BuiltInProcessingModule& module : builtInModules())
        {
            if (std::none_of(builtInProviders().begin(), builtInProviders().end(),
                             [&module](const BuiltInProcessingProvider& provider)
                             { return provider.id == module.providerId; }))
            {
                qFatal("Processing provider %s is not registered", qPrintable(module.providerId));
            }
        }
    }

    ProcessingModuleRegistry::~ProcessingModuleRegistry() = default;

    void ProcessingModuleRegistry::addProvider(std::unique_ptr<ProcessingProvider> provider)
    {
        m_providers.push_back(std::move(provider));
    }

    QList<ProcessingProviderDescriptor> ProcessingModuleRegistry::providers() const
    {
        QList<ProcessingProviderDescriptor> result;
        for (const auto& provider : m_providers)
        {
            result.append(provider->descriptor());
        }
        return result;
    }

    QList<ProcessingModuleDescriptor> ProcessingModuleRegistry::descriptors() const
    {
        QList<ProcessingModuleDescriptor> result;
        for (const auto& provider : m_providers)
        {
            const ProcessingProviderDescriptor providerDescriptor = provider->descriptor();
            if (!providerDescriptor.available())
            {
                continue;
            }
            for (ProcessingModuleDescriptor descriptor : provider->modules())
            {
                descriptor.providerId = providerDescriptor.id;
                result.append(descriptor);
            }
        }
        std::sort(result.begin(), result.end(),
                  [](const ProcessingModuleDescriptor& a, const ProcessingModuleDescriptor& b)
                  {
                      return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
                  });
        return result;
    }

    ProcessingModuleDescriptor ProcessingModuleRegistry::descriptor(const QString& moduleId) const
    {
        const ProcessingProvider* provider = providerOf(moduleId);
        if (!provider)
        {
            return {};
        }
        for (ProcessingModuleDescriptor descriptor : provider->modules())
        {
            if (descriptor.id == moduleId.trimmed())
            {
                descriptor.providerId = provider->descriptor().id;
                return descriptor;
            }
        }
        return {};
    }

    std::unique_ptr<ProcessingModule> ProcessingModuleRegistry::create(const QString& moduleId) const
    {
        const ProcessingProvider* provider = providerOf(moduleId);
        if (!provider)
        {
            return {};
        }
        std::unique_ptr<ProcessingModule> module = provider->create(moduleId.trimmed());
        return module && module->id() == moduleId.trimmed() ? std::move(module) : nullptr;
    }

    const ProcessingProvider* ProcessingModuleRegistry::providerOf(const QString& moduleId) const
    {
        const QString providerId = moduleId.trimmed().section(QLatin1Char('.'), 0, 0);
        for (const auto& provider : m_providers)
        {
            const ProcessingProviderDescriptor descriptor = provider->descriptor();
            if (descriptor.id == providerId)
            {
                return descriptor.available() ? provider.get() : nullptr;
            }
        }
        return nullptr;
    }
}
