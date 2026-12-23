#pragma once

#include "scopeone/ProcessingTypes.h"

#include <QList>
#include <QString>
#include <memory>

namespace scopeone::core::internal
{
    // One source of processing modules. It translates the terms of its library or scripts into
    // module descriptors, so the registry and everything above it see only ScopeOne's terms.
    class ProcessingProvider
    {
    public:
        virtual ~ProcessingProvider() = default;

        virtual ProcessingProviderDescriptor descriptor() const = 0;
        // The modules it offers now, each with an id that starts with the provider's id and a dot
        virtual QList<ProcessingModuleDescriptor> modules() const = 0;
        virtual std::unique_ptr<ProcessingModule> create(const QString& moduleId) const = 0;
    };
}
