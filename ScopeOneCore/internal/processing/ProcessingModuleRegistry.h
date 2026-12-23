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

    enum class ProcessingDevice
    {
        Fixed = -1,
        CPU,
        GPU
    };

    // One implementation of a module. Implementations of one module id on different devices
    // become one module with a Device parameter that lists the devices of this computer.
    struct BuiltInProcessingModule
    {
        QString providerId;
        ProcessingDevice device;
        // Whether the device can run it on this computer, always when null
        bool (*available)();
        // Called when a registry is built and not while Core is loaded, so a descriptor that
        // depends on the computer, such as the ONNX Runtime execution providers, is made then
        ProcessingModuleDescriptor (*describe)();
        std::unique_ptr<ProcessingModule> (*create)();
    };

    // Called while Core is loaded, before any registry exists
    bool addBuiltInProcessingProvider(const BuiltInProcessingProvider& provider);
    bool addBuiltInProcessingModule(const BuiltInProcessingModule& module);
}

// Adds the CPU implementation of a module with its descriptor to the provider ProviderId. Placed
// once at the end of the module's source file, so the registry and the processing list need no change.
#define SCOPEONE_REGISTER_PROCESSING_MODULE(Module, ProviderId, ...)                             \
    SCOPEONE_REGISTER_PROCESSING_MODULE_ON(Module, ProviderId, Fixed, nullptr, __VA_ARGS__)

// Adds the implementation of a module on Device, which Available says the computer has
#define SCOPEONE_REGISTER_PROCESSING_MODULE_ON(Module, ProviderId, Device, Available, ...)       \
    namespace                                                                                    \
    {                                                                                            \
        [[maybe_unused]] const bool processingModuleRegistered =                                 \
            ::scopeone::core::internal::addBuiltInProcessingModule(                              \
                {QStringLiteral(ProviderId),                                                     \
                 ::scopeone::core::internal::ProcessingDevice::Device,                           \
                 Available,                                                                      \
                 []() { return ::scopeone::core::ProcessingModuleDescriptor{__VA_ARGS__}; },     \
                 []() -> std::unique_ptr<::scopeone::core::ProcessingModule>                     \
                 { return std::make_unique<Module>(); }});                                       \
    }
