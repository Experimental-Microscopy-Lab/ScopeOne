#include "internal/processing/ProcessingModuleRegistry.h"

#include <QSet>

#include <algorithm>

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

        class BuiltInProvider final : public ProcessingProvider
        {
        public:
            explicit BuiltInProvider(const BuiltInProcessingProvider& provider)
                : m_descriptor{provider.id, provider.name, provider.unavailableReason()}
            {
                QSet<QString> ids;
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
                        || !descriptor.id.startsWith(provider.id + QLatin1Char('.'))
                        || ids.contains(descriptor.id))
                    {
                        qFatal("Processing module %s is registered twice, has an invalid descriptor "
                               "or an id that does not start with its provider",
                               qPrintable(descriptor.id));
                    }
                    ids.insert(descriptor.id);
                    m_modules.append({descriptor, module.create});
                }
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
                    if (entry.descriptor.id == moduleId)
                    {
                        return entry.create();
                    }
                }
                return {};
            }

        private:
            struct Entry
            {
                ProcessingModuleDescriptor descriptor;
                std::unique_ptr<ProcessingModule> (*create)();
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
