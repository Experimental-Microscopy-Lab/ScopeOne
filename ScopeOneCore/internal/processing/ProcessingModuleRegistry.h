#pragma once

#include "internal/processing/ProcessingProvider.h"

#include <memory>
#include <vector>

namespace scopeone::core::internal
{
    class ProcessingModuleRegistry
    {
    public:
        // Builds the providers built into Core, each with the modules that named it in
        // SCOPEONE_REGISTER_PROCESSING_MODULE
        ProcessingModuleRegistry();
        ~ProcessingModuleRegistry();

        void addProvider(std::unique_ptr<ProcessingProvider> provider);
        QList<ProcessingProviderDescriptor> providers() const;
        // The modules of the available providers, sorted by name, so the versions of one operation
        // from different providers are listed together
        QList<ProcessingModuleDescriptor> descriptors() const;
        ProcessingModuleDescriptor descriptor(const QString& moduleId) const;
        std::unique_ptr<ProcessingModule> create(const QString& moduleId) const;

    private:
        // The available provider whose id is the part of the module id before the first dot
        const ProcessingProvider* providerOf(const QString& moduleId) const;

        std::vector<std::unique_ptr<ProcessingProvider>> m_providers;
    };

    // Whether the descriptor has an id, a name and parameters with distinct keys and names
    bool validProcessingModuleDescriptor(const ProcessingModuleDescriptor& descriptor);

    struct BuiltInProcessingProvider
    {
        QString id;
        QString name;
        QString (*unavailableReason)();
    };

    struct BuiltInProcessingModule
    {
        QString providerId;
        // Called when a registry is built and not while Core is loaded, so a descriptor that
        // depends on the computer, such as the ONNX Runtime execution providers, is made then
        ProcessingModuleDescriptor (*describe)();
        std::unique_ptr<ProcessingModule> (*create)();
    };

    // Called while Core is loaded, before any registry exists
    bool addBuiltInProcessingProvider(const BuiltInProcessingProvider& provider);
    bool addBuiltInProcessingModule(const BuiltInProcessingModule& module);
}

// Adds a provider built into Core. UnavailableReason returns why it cannot be used on this
// computer, or an empty string.
#define SCOPEONE_REGISTER_PROCESSING_PROVIDER(Id, Name, UnavailableReason)                        \
    namespace                                                                                    \
    {                                                                                            \
        [[maybe_unused]] const bool processingProviderRegistered =                               \
            ::scopeone::core::internal::addBuiltInProcessingProvider(                            \
                {QStringLiteral(Id), QStringLiteral(Name), UnavailableReason});                  \
    }

// Adds one module with its descriptor to the provider ProviderId. Placed once at the end of the
// module's source file, so the registry and the processing list need no change.
#define SCOPEONE_REGISTER_PROCESSING_MODULE(Module, ProviderId, ...)                             \
    namespace                                                                                    \
    {                                                                                            \
        [[maybe_unused]] const bool processingModuleRegistered =                                 \
            ::scopeone::core::internal::addBuiltInProcessingModule(                              \
                {QStringLiteral(ProviderId),                                                     \
                 []() { return ::scopeone::core::ProcessingModuleDescriptor{__VA_ARGS__}; },     \
                 []() -> std::unique_ptr<::scopeone::core::ProcessingModule>                     \
                 { return std::make_unique<Module>(); }});                                       \
    }
