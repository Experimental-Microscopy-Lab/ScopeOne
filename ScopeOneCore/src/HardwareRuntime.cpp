#include "internal/HardwareRuntime.h"

#include "internal/DaqDeviceManager.h"
#include "internal/MicroManagerProvider.h"
#include "internal/SignalSourceManager.h"
#include "scopeone/Camera.h"
#include "scopeone/HardwareConfiguration.h"

#include <algorithm>
#include <cmath>
#include <QDebug>
#include <QMetaObject>
#include <functional>
#include <QScopeGuard>
#include <future>
#include <QSet>
#include <QThread>
#include <QFileInfo>
#include <QJsonArray>
#include <utility>

namespace scopeone::core::internal
{
    namespace
    {
        thread_local std::optional<HardwareRuntime::Run> t_run;

        // The writes of a named run go to the action log
        bool inNamedRun() { return t_run && !t_run->name.isEmpty(); }

        bool sameSettings(const std::vector<scopeone::core::ConfigSetting>& a,
                          const std::vector<scopeone::core::ConfigSetting>& b)
        {
            return !a.empty() && a.size() == b.size()
                && std::equal(a.begin(), a.end(), b.begin(), [](const auto& x, const auto& y)
                              { return x.device == y.device && x.property == y.property && x.value == y.value; });
        }

        // Property values compare as numbers when both are, so 1 and 1.000 are the same setting
        bool propertyValuesEqual(const QString& a, const QString& b)
        {
            bool aIsNumber = false;
            bool bIsNumber = false;
            const double x = a.toDouble(&aIsNumber);
            const double y = b.toDouble(&bIsNumber);
            return aIsNumber && bIsNumber ? x == y : a == b;
        }

        // Calls through to a provider, or reports that nothing serves the request
        template <class Provider, class Call>
        bool forward(Provider* provider, const char* missing, QString* errorMessage, Call&& call)
        {
            if (!provider)
            {
                if (errorMessage)
                {
                    *errorMessage = QString::fromLatin1(missing);
                }
                return false;
            }
            return call(*provider);
        }

        void stopCameras(const DeviceRegistry& registry, const QString& providerId)
        {
            const DevicePtr provider = registry.provider(providerId);
            auto* cameraProvider = dynamic_cast<Camera*>(provider.get());
            if (!cameraProvider)
            {
                return;
            }
            for (const HardwareDeviceDescriptor& device : registry.devices())
            {
                if (device.providerId == providerId && device.kind == HardwareDeviceKind::Camera)
                {
                    cameraProvider->stopPreview(device.deviceId);
                }
            }
        }

        void detachCamera(const DeviceRegistry& registry, const QString& providerId)
        {
            stopCameras(registry, providerId);
            const DevicePtr provider = registry.provider(providerId);
            if (auto* cameraProvider = dynamic_cast<Camera*>(provider.get()))
            {
                cameraProvider->setPreviewStateSink({});
            }
            if (auto* frameSource = dynamic_cast<CameraFrameSource*>(provider.get()))
            {
                frameSource->setFrameDelivery(nullptr);
            }
            if (auto* notifier = dynamic_cast<PropertyNotifier*>(provider.get()))
            {
                notifier->setPropertySink({});
            }
        }
    }

    DeviceRegistry::DeviceRegistry(QObject* parent)
        : QObject(parent)
    {
    }

    void DeviceRegistry::clear()
    {
        {
            QWriteLocker locker(&m_lock);
            if (m_providers.isEmpty())
            {
                return;
            }
            m_providers.clear();
        }
        emit changed();
    }

    bool DeviceRegistry::registerProvider(
        const DevicePtr& provider,
        const HardwareProviderDescriptor& descriptor,
        const QList<HardwareDeviceDescriptor>& devices)
    {
        if (!provider)
        {
            return false;
        }
        const QString providerId = descriptor.id.trimmed();
        if (providerId.isEmpty() || descriptor.id != providerId)
        {
            return false;
        }
        QSet<QString> logicalIds;
        for (const HardwareDeviceDescriptor& device : devices)
        {
            const QString logicalId = device.deviceId.trimmed();
            if (logicalId.isEmpty()
                || device.deviceId != logicalId
                || device.providerId != providerId
                || logicalIds.contains(logicalId))
            {
                return false;
            }
            logicalIds.insert(logicalId);
        }
        ProviderEntry entry;
        entry.provider = provider;
        entry.descriptor = descriptor;
        entry.devices = devices;
        {
            QWriteLocker locker(&m_lock);
            for (auto providerIt = m_providers.cbegin();
                 providerIt != m_providers.cend();
                 ++providerIt)
            {
                if (providerIt.key() == providerId)
                {
                    continue;
                }
                for (const HardwareDeviceDescriptor& existing : providerIt->devices)
                {
                    if (logicalIds.contains(existing.deviceId))
                    {
                        return false;
                    }
                }
            }
            m_providers.insert(providerId, std::move(entry));
        }
        emit changed();
        return true;
    }

    void DeviceRegistry::unregisterProvider(const QString& providerId)
    {
        bool removed = false;
        {
            QWriteLocker locker(&m_lock);
            removed = m_providers.remove(providerId.trimmed());
        }
        if (removed)
        {
            emit changed();
        }
    }

    QList<HardwareProviderDescriptor> DeviceRegistry::providers() const
    {
        QReadLocker locker(&m_lock);
        QList<HardwareProviderDescriptor> result;
        result.reserve(m_providers.size());
        for (auto it = m_providers.constBegin(); it != m_providers.constEnd(); ++it)
        {
            result.append(it->descriptor);
        }
        std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs)
        {
            return lhs.id < rhs.id;
        });
        return result;
    }

    QList<HardwareDeviceDescriptor> DeviceRegistry::devices() const
    {
        QReadLocker locker(&m_lock);
        QList<HardwareDeviceDescriptor> result;
        for (auto it = m_providers.constBegin(); it != m_providers.constEnd(); ++it)
        {
            result.append(it->devices);
        }
        std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs)
        {
            return lhs.deviceId < rhs.deviceId;
        });
        return result;
    }

    HardwareDeviceDescriptor DeviceRegistry::device(const QString& logicalId) const
    {
        const QString normalizedId = logicalId.trimmed();
        QReadLocker locker(&m_lock);
        for (auto it = m_providers.constBegin(); it != m_providers.constEnd(); ++it)
        {
            for (const HardwareDeviceDescriptor& candidate : it->devices)
            {
                if (candidate.deviceId == normalizedId)
                {
                    return candidate;
                }
            }
        }
        return {};
    }

    DevicePtr DeviceRegistry::provider(const QString& providerId) const
    {
        QReadLocker locker(&m_lock);
        const auto it = m_providers.constFind(providerId.trimmed());
        return it == m_providers.constEnd() ? DevicePtr{} : it->provider;
    }

    DevicePtr DeviceRegistry::providerForDevice(const QString& logicalId) const
    {
        const QString normalizedId = logicalId.trimmed();
        QReadLocker locker(&m_lock);
        for (auto providerIt = m_providers.constBegin();
             providerIt != m_providers.constEnd();
             ++providerIt)
        {
            for (const HardwareDeviceDescriptor& device : providerIt->devices)
            {
                if (device.deviceId == normalizedId)
                {
                    return providerIt->provider;
                }
            }
        }
        return {};
    }

    namespace
    {
        // Starts the live view of one camera or of All, and stops those it started when one fails
        bool startPreviews(DeviceRegistry& registry, const QString& cameraIdOrAll)
        {
            const QString target = cameraIdOrAll.trimmed();
            if (target.isEmpty())
            {
                return false;
            }
            if (target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0)
            {
                struct StartedCamera
                {
                    Camera* provider;
                    QString cameraId;
                };
                QList<StartedCamera> startedCameras;
                bool found = false;
                for (const HardwareDeviceDescriptor& device : registry.devices())
                {
                    if (device.kind != HardwareDeviceKind::Camera)
                    {
                        continue;
                    }
                    found = true;
                    const DevicePtr provider = registry.provider(device.providerId);
                    auto* cameraProvider = dynamic_cast<Camera*>(provider.get());
                    if (!cameraProvider)
                    {
                        for (auto it = startedCameras.crbegin(); it != startedCameras.crend(); ++it)
                        {
                            it->provider->stopPreview(it->cameraId);
                        }
                        return false;
                    }
                    if (cameraProvider->isPreviewRunning(device.deviceId))
                    {
                        continue;
                    }
                    if (!cameraProvider->startPreview(device.deviceId))
                    {
                        for (auto it = startedCameras.crbegin(); it != startedCameras.crend(); ++it)
                        {
                            it->provider->stopPreview(it->cameraId);
                        }
                        return false;
                    }
                    startedCameras.append({cameraProvider, device.deviceId});
                }
                return found;
            }
            const DevicePtr provider = registry.providerForDevice(target);
            auto* cameraProvider = dynamic_cast<Camera*>(provider.get());
            return cameraProvider && cameraProvider->startPreview(target);
        }

        bool stopPreviews(DeviceRegistry& registry, const QString& cameraIdOrAll)
        {
            const QString target = cameraIdOrAll.trimmed();
            if (target.isEmpty())
            {
                return false;
            }
            if (target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0)
            {
                bool found = false;
                bool stopped = true;
                for (const HardwareDeviceDescriptor& device : registry.devices())
                {
                    if (device.kind != HardwareDeviceKind::Camera)
                    {
                        continue;
                    }
                    found = true;
                    const DevicePtr provider = registry.provider(device.providerId);
                    auto* cameraProvider = dynamic_cast<Camera*>(provider.get());
                    if (!cameraProvider)
                    {
                        stopped = false;
                        continue;
                    }
                    if (cameraProvider->isPreviewRunning(device.deviceId))
                    {
                        stopped = cameraProvider->stopPreview(device.deviceId) && stopped;
                    }
                }
                return found && stopped;
            }
            const DevicePtr provider = registry.providerForDevice(target);
            auto* cameraProvider = dynamic_cast<Camera*>(provider.get());
            return cameraProvider && cameraProvider->stopPreview(target);
        }
    }

    HardwareRuntime::HardwareRuntime(QObject* parent)
        : QObject(parent)
          , m_registry(this)
          , m_microManager(std::make_shared<MicroManagerProvider>())
    {
        connect(&m_registry, &DeviceRegistry::changed,
                this, &HardwareRuntime::devicesChanged);
        connect(&m_frameDelivery, &CameraFrameDelivery::frameReady,
                this, &HardwareRuntime::frameReady);
        m_signalSourceManager = new SignalSourceManager(&m_registry, this);
        m_daqDeviceManager = new DaqDeviceManager(&m_registry, this);
        registerProvider(m_microManager);
    }

    Camera* HardwareRuntime::cameraForDevice(const QString& logicalId) const
    {
        const DevicePtr provider = m_registry.providerForDevice(logicalId);
        return dynamic_cast<Camera*>(provider.get());
    }

    Device* HardwareRuntime::propertyDeviceForDevice(
        const QString& logicalId) const
    {
        // The roles in presets are those of Micro-Manager, the only provider that holds roles itself
        if (logicalId.trimmed() == HardwareConfiguration::coreDevice()) return m_microManager.get();
        const DevicePtr provider = m_registry.providerForDevice(logicalId);
        return dynamic_cast<Device*>(provider.get());
    }

    XYStage* HardwareRuntime::xyStageForDevice(const QString& logicalId) const
    {
        const DevicePtr provider = m_registry.providerForDevice(logicalId);
        return dynamic_cast<XYStage*>(provider.get());
    }

    ZStage* HardwareRuntime::zStageForDevice(const QString& logicalId) const
    {
        const DevicePtr provider = m_registry.providerForDevice(logicalId);
        return dynamic_cast<ZStage*>(provider.get());
    }

    Shutter* HardwareRuntime::shutterForDevice(const QString& logicalId) const
    {
        const DevicePtr provider = m_registry.providerForDevice(logicalId);
        return dynamic_cast<Shutter*>(provider.get());
    }

    StateDevice* HardwareRuntime::stateDeviceForDevice(const QString& logicalId) const
    {
        const DevicePtr provider = m_registry.providerForDevice(logicalId);
        return dynamic_cast<StateDevice*>(provider.get());
    }

    // AutoShutter as in MMCore, the shutter of the Shutter role is open while a camera takes images
    bool HardwareRuntime::startPreview(const QString& cameraIdOrAll)
    {
        const bool openShutter = m_autoShutter && !anyCameraRunning();
        if (openShutter) setDefaultShutterOpen(true);
        const bool started = startPreviews(m_registry, cameraIdOrAll);
        if (openShutter && !started) setDefaultShutterOpen(false);
        return started;
    }

    bool HardwareRuntime::stopPreview(const QString& cameraIdOrAll)
    {
        return stopPreviews(m_registry, cameraIdOrAll);
    }

    bool HardwareRuntime::isPreviewRunning(const QString& cameraId) const
    {
        Camera* provider = cameraForDevice(cameraId);
        return provider && provider->isPreviewRunning(cameraId);
    }

    bool HardwareRuntime::getExposure(const QString& cameraIdOrAll, double& exposureMs) const
    {
        const QString target = cameraIdOrAll.trimmed();
        if (target.compare(QStringLiteral("All"), Qt::CaseInsensitive) != 0)
        {
            // The camera answers only after its sequence, and reading its exposure from the thread
            // that takes the halt held the halt back until then
            if (const std::optional<double> exposing = exposingMs(target))
            {
                exposureMs = *exposing;
                return true;
            }
            Camera* provider = cameraForDevice(target);
            return provider && provider->getExposure(target, exposureMs);
        }
        bool found = false;
        double commonExposureMs = 0.0;
        for (const HardwareDeviceDescriptor& device : m_registry.devices())
        {
            if (device.kind != HardwareDeviceKind::Camera)
            {
                continue;
            }
            double deviceExposureMs = 0.0;
            if (!getExposure(device.deviceId, deviceExposureMs))
            {
                return false;
            }
            if (found && !qFuzzyCompare(commonExposureMs + 1.0, deviceExposureMs + 1.0))
            {
                return false;
            }
            commonExposureMs = deviceExposureMs;
            found = true;
        }
        if (found)
        {
            exposureMs = commonExposureMs;
        }
        return found;
    }

    HardwareRuntime::RunContext::RunContext(const Run& run)
        : m_previous(t_run)
    {
        t_run = run;
    }

    HardwareRuntime::RunContext::~RunContext()
    {
        t_run = m_previous;
    }

    HardwareRuntime::Run HardwareRuntime::currentRun() const
    {
        return t_run ? *t_run : newRun({});
    }

    bool HardwareRuntime::runHalted() const
    {
        return t_run && halted(*t_run);
    }

    bool HardwareRuntime::refusedByHalt(QString* errorMessage) const
    {
        if (!runHalted()) return false;
        if (errorMessage) *errorMessage = QStringLiteral("ScopeOne halted");
        return true;
    }

    void HardwareRuntime::halt()
    {
        {
            QMutexLocker locker(&m_haltLightsMutex);
            m_haltLights = lightSources();
        }
        ++m_halts;
    }

    void HardwareRuntime::lightsOff()
    {
        std::vector<LightSourceLine> lights;
        {
            QMutexLocker locker(&m_haltLightsMutex);
            lights = m_haltLights;
        }
        const auto report = [this](const QString& name, bool ok, const QString& error)
        {
            if (ok) return;
            qCritical().noquote() << QStringLiteral("The halt could not turn off %1: %2").arg(name, error);
            if (m_actionLogger)
            {
                m_actionLogger(QStringLiteral("halt_light_off"), {{QStringLiteral("name"), name}}, false, error);
            }
        };
        for (const LightSourceLine& light : lights)
        {
            if (light.enableProperty.isEmpty()) continue;
            QString error;
            Device* provider = propertyDeviceForDevice(light.enableDevice);
            const bool ok = provider
                && reported({{light.enableDevice, light.enableProperty, light.offValue}},
                            [&] { return provider->setProperty(light.enableDevice, light.enableProperty,
                                                               light.offValue, &error); });
            report(light.name, ok, error);
        }
        const QString shutter = defaultShutter();
        if (!shutter.isEmpty())
        {
            QString error;
            const bool ok = setDefaultShutterOpen(false, &error);
            report(shutter, ok, error);
        }
    }

    template <typename Write>
    bool HardwareRuntime::logged(const QString& operation, const QJsonObject& parameters, QString* errorMessage,
                                 Write write)
    {
        // Each run looked at the halt on its own, and what it put back at its end moved the stages and
        // switched the light on again after the halt
        if (refusedByHalt(errorMessage))
        {
            return false;
        }
        QString error;
        const bool ok = write(errorMessage ? errorMessage : &error);
        // A preset that was being set when the halt came switched its light on after the halt had
        // turned it off
        if (runHalted())
        {
            lightsOff();
        }
        if (inNamedRun() && m_actionLogger)
        {
            QJsonObject entry = parameters;
            entry.insert(QStringLiteral("run"), t_run->name);
            m_actionLogger(operation, entry, ok, ok ? QString() : (errorMessage ? *errorMessage : error));
        }
        return ok;
    }

    bool HardwareRuntime::setCameraExposure(const QString& cameraId, double exposureMs)
    {
        Camera* provider = cameraForDevice(cameraId);
        if (!provider || !provider->setExposure(cameraId, exposureMs)) return false;
        // The camera can take a value near the one asked for
        provider->getExposure(cameraId, exposureMs);
        emit propertyChanged(cameraId, QStringLiteral("Exposure"), QString::number(exposureMs, 'g', 10));
        return true;
    }

    bool HardwareRuntime::setExposure(const QString& cameraIdOrAll, double exposureMs, QString* errorMessage)
    {
        return logged(QStringLiteral("set_exposure"),
                      {{QStringLiteral("camera"), cameraIdOrAll}, {QStringLiteral("exposureMs"), exposureMs}},
                      errorMessage, [&](QString* errorMessage)
    {
        const QString target = cameraIdOrAll.trimmed();
        if (refusedWhileExposing(target, errorMessage)) return false;
        if (target.compare(QStringLiteral("All"), Qt::CaseInsensitive) != 0)
        {
            return checkLimit(target, QStringLiteral("Exposure"), exposureMs, errorMessage)
                && setCameraExposure(target, exposureMs);
        }
        // All cameras are checked before the first one changes
        for (const HardwareDeviceDescriptor& device : m_registry.devices())
        {
            if (device.kind == HardwareDeviceKind::Camera
                && !checkLimit(device.deviceId, QStringLiteral("Exposure"), exposureMs, errorMessage))
            {
                return false;
            }
        }
        bool ok = false;
        bool all = true;
        for (const HardwareDeviceDescriptor& device : m_registry.devices())
        {
            if (device.kind != HardwareDeviceKind::Camera)
            {
                continue;
            }
            ok = true;
            all = setCameraExposure(device.deviceId, exposureMs) && all;
        }
        return ok && all;
    });
    }

    QStringList HardwareRuntime::listProperties(const QString& cameraId)
    {
        Device* provider = propertyDeviceForDevice(cameraId);
        return provider ? provider->listProperties(cameraId) : QStringList{};
    }

    QString HardwareRuntime::getProperty(const QString& cameraId,
                                         const QString& name,
                                         bool fromCache)
    {
        const QString key = cameraId.trimmed() + QLatin1Char('\n') + name;
        const bool exposing = exposingMs(cameraId).has_value();
        // A DriverHost answers only after the sequence of its camera, also from its cache
        if (exposing)
        {
            QMutexLocker locker(&m_exposingMutex);
            const auto known = m_knownProperties.constFind(key);
            if (known != m_knownProperties.cend()) return known.value();
        }
        Device* provider = propertyDeviceForDevice(cameraId);
        const QString value = provider ? provider->getProperty(cameraId, name, fromCache || exposing) : QString{};
        QMutexLocker locker(&m_exposingMutex);
        m_knownProperties.insert(key, value);
        return value;
    }

    template <typename Write>
    bool HardwareRuntime::reported(const std::vector<ConfigSetting>& settings, Write write)
    {
        QStringList before;
        for (const ConfigSetting& setting : settings)
        {
            before.append(getProperty(setting.device, setting.property, true));
        }
        const bool ok = write();
        for (std::size_t index = 0; index < settings.size(); ++index)
        {
            const ConfigSetting& setting = settings[index];
            const QString value = getProperty(setting.device, setting.property, true);
            if (value != before[static_cast<qsizetype>(index)])
            {
                emit propertyChanged(setting.device, setting.property, value);
            }
        }
        return ok;
    }

    bool HardwareRuntime::setProperty(const QString& cameraId,
                                      const QString& name,
                                      const QString& value,
                                      QString* errorMessage)
    {
        return logged(QStringLiteral("set_property"),
                      {{QStringLiteral("device"), cameraId}, {QStringLiteral("property"), name},
                       {QStringLiteral("value"), value}},
                      errorMessage, [&](QString* errorMessage)
        {
            if (refusedWhileExposing(cameraId, errorMessage)) return false;
            Device* provider = propertyDeviceForDevice(cameraId);
            return checkPropertyLimit(cameraId, name, value, errorMessage) && provider
                && reported({{cameraId.trimmed(), name.trimmed(), value}},
                            [&] { return provider->setProperty(cameraId, name, value, errorMessage); });
        });
    }

    QString HardwareRuntime::getPropertyType(const QString& cameraId, const QString& name)
    {
        Device* provider = propertyDeviceForDevice(cameraId);
        return provider ? provider->getPropertyType(cameraId, name) : QStringLiteral("Unknown");
    }

    bool HardwareRuntime::isPropertyReadOnly(const QString& cameraId, const QString& name)
    {
        Device* provider = propertyDeviceForDevice(cameraId);
        return !provider || provider->isPropertyReadOnly(cameraId, name);
    }

    bool HardwareRuntime::isPropertyPreInit(const QString& cameraId, const QString& name)
    {
        Device* provider = propertyDeviceForDevice(cameraId);
        return provider && provider->isPropertyPreInit(cameraId, name);
    }

    QStringList HardwareRuntime::getAllowedPropertyValues(const QString& cameraId,
                                                          const QString& name)
    {
        Device* provider = propertyDeviceForDevice(cameraId);
        return provider ? provider->getAllowedPropertyValues(cameraId, name) : QStringList{};
    }

    bool HardwareRuntime::hasPropertyLimits(const QString& cameraId, const QString& name)
    {
        Device* provider = propertyDeviceForDevice(cameraId);
        return provider && provider->hasPropertyLimits(cameraId, name);
    }

    double HardwareRuntime::getPropertyLowerLimit(const QString& cameraId, const QString& name)
    {
        Device* provider = propertyDeviceForDevice(cameraId);
        return provider ? provider->getPropertyLowerLimit(cameraId, name) : 0.0;
    }

    double HardwareRuntime::getPropertyUpperLimit(const QString& cameraId, const QString& name)
    {
        Device* provider = propertyDeviceForDevice(cameraId);
        return provider ? provider->getPropertyUpperLimit(cameraId, name) : 0.0;
    }

    bool HardwareRuntime::setROI(const QString& cameraId,
                                 int x,
                                 int y,
                                 int width,
                                 int height)
    {
        if (refusedWhileExposing(cameraId, nullptr)) return false;
        Camera* provider = cameraForDevice(cameraId);
        return provider && provider->setROI(cameraId, x, y, width, height);
    }

    bool HardwareRuntime::clearROI(const QString& cameraId)
    {
        if (refusedWhileExposing(cameraId, nullptr)) return false;
        Camera* provider = cameraForDevice(cameraId);
        return provider && provider->clearROI(cameraId);
    }

    bool HardwareRuntime::getROI(const QString& cameraId,
                                 int& x,
                                 int& y,
                                 int& width,
                                 int& height)
    {
        Camera* provider = cameraForDevice(cameraId);
        return provider && provider->getROI(cameraId, x, y, width, height);
    }

    // Notes the cameras as exposing and gives their exposures, read here as a channel preset or
    // another client may have set them
    QHash<QString, double> HardwareRuntime::beginExposing(const QStringList& cameraIds)
    {
        QHash<QString, double> exposuresMs;
        for (const QString& cameraId : cameraIds)
        {
            double exposureMs = 0.0;
            getExposure(cameraId, exposureMs);
            exposuresMs.insert(cameraId, exposureMs);
        }
        QMutexLocker locker(&m_exposingMutex);
        m_exposing.insert(exposuresMs);
        return exposuresMs;
    }

    void HardwareRuntime::endExposing(const QStringList& cameraIds)
    {
        QMutexLocker locker(&m_exposingMutex);
        for (const QString& cameraId : cameraIds)
        {
            m_exposing.remove(cameraId);
        }
    }

    std::optional<double> HardwareRuntime::exposingMs(const QString& cameraIdOrAll) const
    {
        const QString target = cameraIdOrAll.trimmed();
        QMutexLocker locker(&m_exposingMutex);
        const auto it = target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0
            ? m_exposing.cbegin()
            : m_exposing.constFind(target);
        return it == m_exposing.cend() ? std::nullopt : std::optional(it.value());
    }

    // A setting of a camera that takes images waited for the end of its sequence, and a halt behind it
    bool HardwareRuntime::refusedWhileExposing(const QString& cameraIdOrAll, QString* errorMessage) const
    {
        if (!exposingMs(cameraIdOrAll)) return false;
        if (errorMessage) *errorMessage = QStringLiteral("The camera is taking images: %1").arg(cameraIdOrAll);
        return true;
    }

    // Each camera opened and closed the shared shutter itself, so the first to finish closed it while
    // another was still exposing. The timeout follows the exposure, as a fixed one failed long ones.
    bool HardwareRuntime::snap(const QStringList& cameraIds,
                               QMap<QString, ImageFrame>& frames,
                               QHash<QString, double>& exposuresMs,
                               QString* errorMessage)
    {
        if (refusedByHalt(errorMessage)) return false;
        exposuresMs = beginExposing(cameraIds);
        const auto ended = qScopeGuard([this, &cameraIds]() { endExposing(cameraIds); });
        const double exposureMs = exposuresMs.isEmpty()
            ? 0.0
            : *std::max_element(exposuresMs.cbegin(), exposuresMs.cend());
        const int timeoutMs = static_cast<int>((std::max)(1500.0, exposureMs * 4.0 + 500.0));
        // A shutter that failed to open still gave an image, of the dark sample, and one that failed
        // to close left the sample lit, and both passed as a good snap
        // A rig without a shutter has nothing to open, and every snap on it failed
        const bool openShutter = m_autoShutter && !anyCameraRunning() && !defaultShutter().isEmpty();
        if (openShutter && !setDefaultShutterOpen(true, errorMessage)) return false;
        std::vector<std::pair<QString, std::future<ImageFrame>>> captures;
        for (const QString& cameraId : cameraIds)
        {
            captures.emplace_back(cameraId, std::async(std::launch::async, [this, cameraId, timeoutMs]()
            {
                ImageFrame frame;
                Camera* provider = cameraForDevice(cameraId);
                return provider && provider->snap(cameraId, frame, timeoutMs) ? frame : ImageFrame{};
            }));
        }
        bool ok = true;
        for (auto& [cameraId, capture] : captures)
        {
            ImageFrame frame = capture.get();
            if (!frame.isValid())
            {
                if (errorMessage && ok) *errorMessage = QStringLiteral("Failed to capture frame from camera: %1").arg(cameraId);
                ok = false;
                continue;
            }
            frame.cameraId = cameraId;
            frames.insert(cameraId, std::move(frame));
        }
        return (!openShutter || setDefaultShutterOpen(false, ok ? errorMessage : nullptr)) && ok;
    }

    bool HardwareRuntime::supportsSequence(const QString& cameraId) const
    {
        Camera* provider = cameraForDevice(cameraId);
        return provider && provider->supportsSequence(cameraId);
    }

    bool HardwareRuntime::snapSequence(const QString& cameraId,
                                       int count,
                                       std::vector<ImageFrame>& frames,
                                       QHash<QString, double>& exposuresMs,
                                       const std::function<bool()>& canceled)
    {
        Camera* provider = cameraForDevice(cameraId);
        if (!provider || refusedByHalt(nullptr)) return false;
        exposuresMs = beginExposing({cameraId});
        const auto ended = qScopeGuard([this, &cameraId]() { endExposing({cameraId}); });
        // The wait for each image, as pymmcore-plus bounds it
        const int timeoutMs = static_cast<int>((std::max)(5000.0, exposuresMs.value(cameraId) * 5.0));
        const bool openShutter = m_autoShutter && !anyCameraRunning() && !defaultShutter().isEmpty();
        if (openShutter && !setDefaultShutterOpen(true)) return false;
        const bool ok = provider->snapSequence(cameraId, count, frames, timeoutMs, canceled);
        return (!openShutter || setDefaultShutterOpen(false)) && ok;
    }

    QList<QPair<CameraFrameSource*, QStringList>> HardwareRuntime::frameSourcesFor(
        const QStringList& cameraIds) const
    {
        QHash<CameraFrameSource*, QStringList> grouped;
        for (const QString& cameraId : cameraIds)
        {
            const QString normalizedId = cameraId.trimmed();
            const DevicePtr provider = m_registry.providerForDevice(normalizedId);
            if (auto* source = dynamic_cast<CameraFrameSource*>(provider.get()))
            {
                QStringList& providerCameraIds = grouped[source];
                if (!providerCameraIds.contains(normalizedId))
                {
                    providerCameraIds.append(normalizedId);
                }
            }
        }
        QList<QPair<CameraFrameSource*, QStringList>> result;
        for (auto it = grouped.cbegin(); it != grouped.cend(); ++it)
        {
            result.append({it.key(), it.value()});
        }
        return result;
    }

    // Switches each camera to its mode, and every camera back when one provider refuses
    bool HardwareRuntime::applyFrameDeliveryModes(const QHash<QString, FrameDeliveryMode>& modes)
    {
        const auto apply = [this](const QStringList& cameraIds,
                                  const std::function<FrameDeliveryMode(const QString&)>& modeOf)
        {
            for (const auto& [source, providerCameraIds] : frameSourcesFor(cameraIds))
            {
                for (const FrameDeliveryMode mode : {FrameDeliveryMode::PreviewLatest,
                                                     FrameDeliveryMode::LatestOnly,
                                                     FrameDeliveryMode::AllFrames})
                {
                    QStringList ids;
                    for (const QString& cameraId : providerCameraIds)
                    {
                        if (modeOf(cameraId) == mode) ids.append(cameraId);
                    }
                    if (!ids.isEmpty() && !source->setFrameDeliveryMode(ids, mode))
                    {
                        return false;
                    }
                }
            }
            return true;
        };
        if (apply(modes.keys(), [&modes](const QString& cameraId) { return modes.value(cameraId); }))
        {
            return true;
        }
        apply(modes.keys(), [this](const QString& cameraId) { return m_frameDelivery.mode(cameraId); });
        return false;
    }

    void HardwareRuntime::setFrameDeliveryPaused(const QStringList& cameraIds, bool paused)
    {
        for (const auto& [source, providerCameraIds] : frameSourcesFor(cameraIds))
        {
            source->setFrameDeliveryPaused(providerCameraIds, paused);
        }
    }

    // The cameras deliver every frame before recording takes them, and recording lets go of
    // them before the cameras skip frames again
    bool HardwareRuntime::setRecordingFrameDeliveryEnabled(const QStringList& cameraIds, bool enabled,
                                                           QList<ImageFrame>* preTriggerFrames,
                                                           int preTriggerCount)
    {
        // A camera with a pre-trigger buffer stays in AllFrames mode after its recording
        QHash<QString, FrameDeliveryMode> modes;
        for (const QString& cameraId : cameraIds)
        {
            modes.insert(cameraId, enabled || m_frameDelivery.preTriggerEnabled(cameraId)
                                       ? FrameDeliveryMode::AllFrames
                                       : m_frameDelivery.highRateEnabled(cameraId)
                                             ? FrameDeliveryMode::LatestOnly
                                             : FrameDeliveryMode::PreviewLatest);
        }
        if (enabled)
        {
            if (!applyFrameDeliveryModes(modes))
            {
                return false;
            }
            m_frameDelivery.setRecordingEnabled(cameraIds, true, preTriggerFrames, preTriggerCount);
            return true;
        }
        m_frameDelivery.setRecordingEnabled(cameraIds, false);
        applyFrameDeliveryModes(modes);
        return true;
    }

    // The cameras switch first, so a refused switch leaves the buffers and the modes as they were
    bool HardwareRuntime::setPreTriggerFrames(const QHash<QString, int>& frameCounts,
                                              const QHash<QString, qint64>& byteLimits)
    {
        QHash<QString, FrameDeliveryMode> modes;
        for (const HardwareDeviceDescriptor& device : devices())
        {
            // Only cameras whose buffer turns on or off switch, as pushing every camera refused triggers
            // without pre-trigger frames whenever one camera could not take a mode
            const QString& cameraId = device.deviceId;
            if (device.kind == HardwareDeviceKind::Camera
                && m_frameDelivery.preTriggerEnabled(cameraId) != (frameCounts.value(cameraId) > 0))
            {
                modes.insert(cameraId, m_frameDelivery.recordingEnabled(cameraId) || frameCounts.value(cameraId) > 0
                                           ? FrameDeliveryMode::AllFrames
                                           : m_frameDelivery.highRateEnabled(cameraId)
                                                 ? FrameDeliveryMode::LatestOnly
                                                 : FrameDeliveryMode::PreviewLatest);
            }
        }
        if (!applyFrameDeliveryModes(modes))
        {
            return false;
        }
        m_frameDelivery.setPreTriggerFrames(frameCounts, byteLimits);
        return true;
    }

    bool HardwareRuntime::setPreviewFrameInterval(int intervalMs)
    {
        setPreviewFrameIntervalMs(intervalMs);
        QHash<QString, FrameDeliveryMode> modes;
        for (const HardwareDeviceDescriptor& device : devices())
        {
            if (device.kind == HardwareDeviceKind::Camera)
            {
                modes.insert(device.deviceId, m_frameDelivery.mode(device.deviceId));
            }
        }
        return applyFrameDeliveryModes(modes);
    }

    bool HardwareRuntime::setHighRateFrameDeliveryEnabled(const QStringList& cameraIds, bool enabled)
    {
        QHash<QString, FrameDeliveryMode> modes;
        for (const QString& cameraId : cameraIds)
        {
            modes.insert(cameraId, m_frameDelivery.recordingEnabled(cameraId) || m_frameDelivery.preTriggerEnabled(cameraId)
                                       ? FrameDeliveryMode::AllFrames
                                       : enabled ? FrameDeliveryMode::LatestOnly : FrameDeliveryMode::PreviewLatest);
        }
        if (!applyFrameDeliveryModes(modes))
        {
            return false;
        }
        m_frameDelivery.setHighRateEnabled(cameraIds, enabled);
        return true;
    }

    bool HardwareRuntime::isProcessingFrameTokenCurrent(const QString& cameraId, quint64 token)
    {
        return m_frameDelivery.isProcessingFrameCurrent(cameraId, token);
    }

    void HardwareRuntime::finishProcessingFrame(const QString& cameraId, quint64 token)
    {
        m_frameDelivery.finishProcessingFrame(cameraId, token);
    }

    QString HardwareRuntime::defaultXYStage() const
    {
        return roleDevice(QStringLiteral("XYStage"), m_xyStageRole, HardwareDeviceKind::XYStage);
    }

    QString HardwareRuntime::defaultZStage() const
    {
        return roleDevice(QStringLiteral("Focus"), m_focusRole, HardwareDeviceKind::ZStage);
    }

    bool HardwareRuntime::getXYPosition(const QString& deviceId,
                                        double& x,
                                        double& y,
                                        QString* errorMessage) const
    {
        return forward(xyStageForDevice(deviceId), "XY stage provider not available", errorMessage,
                       [&](XYStage& provider)
                       {
                           return provider.getXYPosition(deviceId, x, y, errorMessage);
                       });
    }

    bool HardwareRuntime::getZPosition(const QString& deviceId,
                                       double& z,
                                       QString* errorMessage) const
    {
        return forward(zStageForDevice(deviceId), "Z stage provider not available", errorMessage,
                       [&](ZStage& provider)
                       {
                           return provider.getZPosition(deviceId, z, errorMessage);
                       });
    }

    bool HardwareRuntime::setRelativeXYPosition(const QString& deviceId,
                                                double dx,
                                                double dy,
                                                QString* errorMessage)
    {
        QJsonObject parameters{{QStringLiteral("device"), deviceId}, {QStringLiteral("dx"), dx}, {QStringLiteral("dy"), dy}};
        return logged(QStringLiteral("move_xy_relative"), parameters, errorMessage, [&](QString* errorMessage)
        {
            // A relative move is checked at the position it ends at
            if (limit(deviceId, QStringLiteral("X")) || limit(deviceId, QStringLiteral("Y")))
            {
                double x = 0.0;
                double y = 0.0;
                if (!getXYPosition(deviceId, x, y, errorMessage) || !checkXYLimit(deviceId, x + dx, y + dy, errorMessage))
                {
                    return false;
                }
            }
            const bool ok = forward(xyStageForDevice(deviceId), "XY stage provider not available", errorMessage,
                                    [&](XYStage& provider)
                                    {
                                        return provider.setRelativeXYPosition(deviceId, dx, dy, errorMessage);
                                    });
            double x = 0.0;
            double y = 0.0;
            if (ok && inNamedRun() && getXYPosition(deviceId, x, y))
            {
                parameters.insert(QStringLiteral("position"), QJsonObject{{QStringLiteral("x"), x}, {QStringLiteral("y"), y}});
            }
            return ok;
        });
    }

    bool HardwareRuntime::setRelativeZPosition(const QString& deviceId,
                                               double dz,
                                               QString* errorMessage)
    {
        QJsonObject parameters{{QStringLiteral("device"), deviceId}, {QStringLiteral("dz"), dz}};
        return logged(QStringLiteral("move_z_relative"), parameters, errorMessage, [&](QString* errorMessage)
        {
            if (limit(deviceId, QStringLiteral("Z")))
            {
                double z = 0.0;
                if (!getZPosition(deviceId, z, errorMessage)
                    || !checkLimit(deviceId, QStringLiteral("Z"), z + dz, errorMessage))
                {
                    return false;
                }
            }
            const bool ok = forward(zStageForDevice(deviceId), "Z stage provider not available", errorMessage,
                                    [&](ZStage& provider)
                                    {
                                        return provider.setRelativeZPosition(deviceId, dz, errorMessage);
                                    });
            double z = 0.0;
            if (ok && inNamedRun() && getZPosition(deviceId, z))
            {
                parameters.insert(QStringLiteral("position"), QJsonObject{{QStringLiteral("z"), z}});
            }
            return ok;
        });
    }

    bool HardwareRuntime::setXYPosition(const QString& deviceId,
                                        double x,
                                        double y,
                                        QString* errorMessage)
    {
        return logged(QStringLiteral("move_xy_to"),
                      {{QStringLiteral("device"), deviceId}, {QStringLiteral("x"), x}, {QStringLiteral("y"), y}},
                      errorMessage, [&](QString* errorMessage)
        {
            return checkXYLimit(deviceId, x, y, errorMessage)
                && forward(xyStageForDevice(deviceId), "XY stage provider not available", errorMessage,
                           [&](XYStage& provider)
                           {
                               return provider.setXYPosition(deviceId, x, y, errorMessage);
                           });
        });
    }

    bool HardwareRuntime::setZPosition(const QString& deviceId,
                                       double z,
                                       QString* errorMessage)
    {
        return logged(QStringLiteral("move_z_to"), {{QStringLiteral("device"), deviceId}, {QStringLiteral("z"), z}},
                      errorMessage, [&](QString* errorMessage)
        {
            return checkLimit(deviceId, QStringLiteral("Z"), z, errorMessage)
                && forward(zStageForDevice(deviceId), "Z stage provider not available", errorMessage,
                           [&](ZStage& provider)
                           {
                               return provider.setZPosition(deviceId, z, errorMessage);
                           });
        });
    }

    bool HardwareRuntime::isShutterOpen(const QString& deviceId,
                                        bool& open,
                                        QString* errorMessage) const
    {
        return forward(shutterForDevice(deviceId), "Shutter provider not available", errorMessage,
                       [&](Shutter& provider)
                       {
                           return provider.isShutterOpen(deviceId, open, errorMessage);
                       });
    }

    bool HardwareRuntime::setShutterOpen(const QString& deviceId,
                                         bool open,
                                         QString* errorMessage)
    {
        return forward(shutterForDevice(deviceId), "Shutter provider not available", errorMessage,
                       [&](Shutter& provider)
                       {
                           return provider.setShutterOpen(deviceId, open, errorMessage);
                       });
    }

    bool HardwareRuntime::getState(const QString& deviceId,
                                   long& state,
                                   QString* errorMessage) const
    {
        return forward(stateDeviceForDevice(deviceId), "State provider not available", errorMessage,
                       [&](StateDevice& provider)
                       {
                           return provider.getState(deviceId, state, errorMessage);
                       });
    }

    bool HardwareRuntime::setState(const QString& deviceId,
                                   long state,
                                   QString* errorMessage)
    {
        return logged(QStringLiteral("set_state"),
                      {{QStringLiteral("device"), deviceId}, {QStringLiteral("state"), static_cast<double>(state)}},
                      errorMessage, [&](QString* errorMessage)
        {
            return forward(stateDeviceForDevice(deviceId), "State provider not available", errorMessage,
                           [&](StateDevice& provider)
                           {
                               return provider.setState(deviceId, state, errorMessage);
                           });
        });
    }

    QString HardwareRuntime::stateLabel(const QString& deviceId, long state) const
    {
        StateDevice* provider = stateDeviceForDevice(deviceId);
        return provider ? provider->stateLabel(deviceId, state) : QString{};
    }

    // The ScopeOne lines of the cfg file for the devices that are loaded. A device that failed to
    // load or is unloaded takes its lines out of the presets.
    std::vector<ScopeOneConfigGroupLine> HardwareRuntime::scopeOneConfigLines() const
    {
        std::vector<ScopeOneConfigGroupLine> lines;
        for (const ScopeOneConfigGroupLine& line : m_scopeOne.configuration().configGroups)
        {
            if (m_registry.providerForDevice(line.label))
            {
                lines.push_back(line);
            }
        }
        return lines;
    }

    // The light source channels of the cfg file whose devices are all loaded, in cfg order. A
    // channel with a device that failed to load or is unloaded is left out.
    std::vector<LightSourceLine> HardwareRuntime::lightSources() const
    {
        const auto loaded = [this](const QString& device, const QString& property)
        { return property.isEmpty() || m_registry.providerForDevice(device); };
        std::vector<LightSourceLine> sources;
        for (const LightSourceLine& source : m_scopeOne.configuration().lightSources)
        {
            if (!source.powerProperty.isEmpty() && loaded(source.powerDevice, source.powerProperty)
                && loaded(source.enableDevice, source.enableProperty)
                && loaded(source.readingDevice, source.readingProperty))
            {
                sources.push_back(source);
            }
        }
        return sources;
    }

    bool HardwareRuntime::setLightSource(const LightSourceLine& source, QString* errorMessage)
    {
        QString error;
        auto document = m_microManager->readConfiguration(m_configurationPath, &error);
        if (!error.isEmpty()) { if (errorMessage) *errorMessage = error; return false; }
        document.setLightSource(source);
        if (!m_microManager->writeConfiguration(document, m_configurationPath, errorMessage)) return false;
        m_scopeOne.setLightSources(document.lightSources());
        return true;
    }

    // Takes the roles, the light sources and the limits of the cfg file again after an edit,
    // without restarting a device
    bool HardwareRuntime::reloadRoles(QString* errorMessage)
    {
        QString error;
        const auto document = m_microManager->readConfiguration(m_configurationPath, &error);
        if (!error.isEmpty()) { if (errorMessage) *errorMessage = error; return false; }
        applyRoles(document);
        m_scopeOne.setLightSources(document.lightSources());
        return m_microManager->setRoles(document, errorMessage);
    }

    // The preset names of the group in cfg order, which are the Micro-Manager ones first
    QStringList HardwareRuntime::availableConfigs(const QString& groupName) const
    {
        const QString group = groupName.trimmed();
        QStringList presets = m_microManager->availableConfigs(group);
        for (const ScopeOneConfigGroupLine& line : scopeOneConfigLines())
        {
            if (line.group == group && !presets.contains(line.preset))
            {
                presets.append(line.preset);
            }
        }
        return presets;
    }

    // The groups of Micro-Manager, then the groups that only ScopeOne devices define
    QStringList HardwareRuntime::availableConfigGroups() const
    {
        QStringList groups = m_microManager->availableConfigGroups();
        for (const ScopeOneConfigGroupLine& line : scopeOneConfigLines())
        {
            if (!groups.contains(line.group))
            {
                groups.append(line.group);
            }
        }
        return groups;
    }

    // The Micro-Manager settings of the preset, then those of the ScopeOne devices
    std::vector<scopeone::core::ConfigSetting> HardwareRuntime::configSettings(
        const QString& groupName, const QString& configName) const
    {
        std::vector<scopeone::core::ConfigSetting> settings =
            m_microManager->configSettings(groupName.trimmed(), configName);
        for (const ScopeOneConfigGroupLine& line : scopeOneConfigLines())
        {
            if (line.group == groupName.trimmed() && line.preset == configName)
            {
                settings.push_back({line.label, line.property, line.value});
            }
        }
        return settings;
    }

    // Only Micro-Manager assigns roles in a preset, as settings of its core device, which is no device
    // of ScopeOne
    std::vector<scopeone::core::ConfigSetting> HardwareRuntime::configProperties(
        const QString& groupName, const QString& configName) const
    {
        std::vector<scopeone::core::ConfigSetting> settings = configSettings(groupName, configName);
        std::erase_if(settings, [this](const ConfigSetting& setting) { return m_microManager->isRole(setting); });
        return settings;
    }

    QString HardwareRuntime::configShutter(const QString& groupName, const QString& configName) const
    {
        return m_microManager->configRole(groupName.trimmed(), configName, QStringLiteral("Shutter"));
    }

    // The first preset of the group that both parts match. The ScopeOne values come from the cache
    // of the DriverHost clients, so the refresh of the interface sends nothing to the devices.
    QString HardwareRuntime::currentConfig(const QString& groupName) const
    {
        const QString group = groupName.trimmed();
        const QString microManagerCurrent = m_microManager->currentConfig(group);
        const QStringList microManagerPresets = m_microManager->availableConfigs(group);
        const std::vector<ScopeOneConfigGroupLine> lines = scopeOneConfigLines();
        for (const QString& preset : availableConfigs(group))
        {
            // Presets that differ only in their ScopeOne part have the same Micro-Manager settings,
            // and Micro-Manager reports just one of them, so the settings are compared.
            if (microManagerPresets.contains(preset) && microManagerCurrent != preset
                && !sameSettings(m_microManager->configSettings(group, preset),
                                 m_microManager->configSettings(group, microManagerCurrent)))
            {
                continue;
            }
            bool matches = true;
            for (const ScopeOneConfigGroupLine& line : lines)
            {
                if (line.group != group || line.preset != preset)
                {
                    continue;
                }
                Device* device = propertyDeviceForDevice(line.label);
                if (!device || !propertyValuesEqual(device->getProperty(line.label, line.property, true),
                                                    line.value))
                {
                    matches = false;
                    break;
                }
            }
            if (matches)
            {
                return preset;
            }
        }
        return {};
    }

    // currentConfig reads the devices of Micro-Manager, too slow to follow each change of a setting
    QString HardwareRuntime::cachedConfig(const QString& groupName)
    {
        for (const QString& preset : availableConfigs(groupName))
        {
            const std::vector<ConfigSetting> settings = configSettings(groupName, preset);
            if (std::all_of(settings.cbegin(), settings.cend(), [this](const ConfigSetting& setting)
                {
                    return propertyValuesEqual(getProperty(setting.device, setting.property, true), setting.value);
                }))
            {
                return preset;
            }
        }
        return {};
    }

    bool HardwareRuntime::applyScopeOneLines(const QList<ScopeOneConfigGroupLine>& lines, QString* errorMessage)
    {
        for (const ScopeOneConfigGroupLine& line : lines)
        {
            if (!m_registry.providerForDevice(line.label))
            {
                continue;
            }
            QString error;
            if (!setProperty(line.label, line.property, line.value, &error))
            {
                if (errorMessage)
                {
                    *errorMessage = QStringLiteral("%1 %2: %3").arg(line.label, line.property, error);
                }
                return false;
            }
        }
        return true;
    }

    // Applies the Micro-Manager part of the preset, if it has one, then the ScopeOne part
    bool HardwareRuntime::setConfig(const QString& groupName,
                                    const QString& configName,
                                    QString* errorMessage)
    {
        return logged(QStringLiteral("set_config"),
                      {{QStringLiteral("group"), groupName}, {QStringLiteral("config"), configName}},
                      errorMessage, [&](QString* errorMessage)
    {
        // A preset that neither side defines is an error, so a misspelt name does not pass as set
        if (!availableConfigs(groupName).contains(configName))
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("No preset %1 in group %2").arg(configName, groupName);
            }
            return false;
        }
        // A preset is refused as a whole when one of its values leaves a limit
        for (const ConfigSetting& setting : configSettings(groupName, configName))
        {
            if (!checkPropertyLimit(setting.device, setting.property, setting.value, errorMessage))
            {
                return false;
            }
        }
        if (m_microManager->availableConfigs(groupName.trimmed()).contains(configName)
            && !reported(m_microManager->configSettings(groupName.trimmed(), configName),
                         [&] { return m_microManager->setConfig(groupName.trimmed(), configName, errorMessage); }))
        {
            return false;
        }
        QList<ScopeOneConfigGroupLine> lines;
        for (const ScopeOneConfigGroupLine& line : m_scopeOne.configuration().configGroups)
        {
            if (line.group == groupName.trimmed() && line.preset == configName)
            {
                lines.append(line);
            }
        }
        return applyScopeOneLines(lines, errorMessage);
    });
    }

    namespace
    {
        bool editError(QString* error, const QString& message)
        {
            if (error) *error = message;
            return false;
        }

        bool validName(const QString& name) { return !name.isEmpty() && HardwareConfiguration::isValidField(name); }

        bool hasGroup(const HardwareConfiguration& document, const QString& name)
        {
            for (const auto& group : document.configGroups())
                if (group.name == name) return true;
            return false;
        }

        bool hasPreset(const HardwareConfiguration& document, const QString& groupName, const QString& presetName)
        {
            for (const auto& group : document.configGroups())
                if (group.name == groupName)
                    for (const auto& preset : group.presets)
                        if (preset.name == presetName) return true;
            return false;
        }
    }

    // Snapshot the affected groups before changing either provider or the file.
    bool HardwareRuntime::editConfigGroups(
        const QStringList& groups,
        const std::function<bool(HardwareConfiguration&, QString*)>& edit, QString* error)
    {
        if (error) error->clear();
        if (m_configurationPath.isEmpty()) return editError(error, QStringLiteral("No configuration file is loaded"));
        QString failure;
        auto document = m_microManager->readConfiguration(m_configurationPath, &failure);
        if (!failure.isEmpty()) return editError(error, failure);

        QList<HardwareConfiguration::Group> mmSnapshot;
        const QStringList mmGroups = m_microManager->availableConfigGroups();
        for (const auto& name : groups)
        {
            if (!mmGroups.contains(name)) continue;
            HardwareConfiguration::Group group{name, {}};
            for (const auto& presetName : m_microManager->availableConfigs(name))
            {
                HardwareConfiguration::Preset preset{presetName, {}};
                for (const auto& setting : m_microManager->configSettings(name, presetName))
                    preset.settings.append(setting);
                group.presets.append(preset);
            }
            mmSnapshot.append(group);
        }
        QList<ScopeOneConfigGroupLine> scopeSnapshot;
        for (const auto& line : m_scopeOne.configuration().configGroups)
            if (groups.contains(line.group)) scopeSnapshot.append(line);

        if (!edit(document, &failure)) return editError(error, failure);
        const auto editedGroups = document.configGroups();
        for (const auto& group : editedGroups)
        {
            if (!groups.contains(group.name)) continue;
            if (!validName(group.name)) return editError(error, QStringLiteral("Invalid group name"));
            for (const auto& preset : group.presets)
            {
                if (!validName(preset.name) || preset.settings.isEmpty())
                    return editError(error, QStringLiteral("Preset needs a valid name and at least one property"));
                for (const auto& setting : preset.settings)
                    if (!validName(setting.device) || !validName(setting.property)
                        || !HardwareConfiguration::isValidField(setting.value, document.namesScopeOneDevice(setting.device)))
                        return editError(error, QStringLiteral("Setting of %1.%2 cannot be written to cfg")
                                         .arg(setting.device, setting.property));
            }
        }

        const auto clear = [&](QStringList& failures)
        {
            for (const auto& name : groups)
            {
                QString reason;
                if (m_microManager->availableConfigGroups().contains(name)
                    && !m_microManager->deleteConfigGroup(name, &reason)) failures.append(reason);
                reason.clear();
                if (!m_scopeOne.deleteConfigGroup(name, &reason)) failures.append(reason);
            }
        };
        QStringList errors;
        clear(errors);
        bool ok = errors.isEmpty();
        if (!ok) failure = errors.join(QStringLiteral("; "));
        for (const auto& group : editedGroups)
        {
            if (!ok || !groups.contains(group.name)) continue;
            ok = m_microManager->defineConfigGroup(group.name, &failure);
            for (const auto& preset : group.presets)
            {
                if (!ok) break;
                std::vector<ConfigSetting> mm;
                QList<ScopeOneConfigGroupLine> scope;
                for (const auto& setting : preset.settings)
                {
                    if (document.namesScopeOneDevice(setting.device))
                        scope.append({group.name, preset.name, setting.device, setting.property, setting.value});
                    else
                        mm.push_back(setting);
                }
                if (!mm.empty()) ok = m_microManager->defineConfig(group.name, preset.name, mm, &failure);
                if (ok && !scope.isEmpty()) ok = m_scopeOne.defineConfig(group.name, preset.name, scope, &failure);
            }
        }
        if (ok) ok = m_microManager->writeConfiguration(document, m_configurationPath, &failure);
        if (ok) return true;

        QStringList recoveryErrors;
        clear(recoveryErrors);
        for (const auto& group : mmSnapshot)
        {
            QString reason;
            if (!m_microManager->defineConfigGroup(group.name, &reason)) recoveryErrors.append(reason);
            for (const auto& preset : group.presets)
            {
                std::vector<ConfigSetting> settings;
                for (const auto& setting : preset.settings) settings.push_back(setting);
                reason.clear();
                if (!m_microManager->defineConfig(group.name, preset.name, settings, &reason))
                    recoveryErrors.append(reason);
            }
        }
        QSet<QString> restored;
        for (const auto& line : scopeSnapshot)
        {
            const QString key = line.group + QChar(0x1f) + line.preset;
            if (restored.contains(key)) continue;
            restored.insert(key);
            QList<ScopeOneConfigGroupLine> settings;
            for (const auto& setting : scopeSnapshot)
                if (setting.group == line.group && setting.preset == line.preset) settings.append(setting);
            QString reason;
            if (!m_scopeOne.defineConfig(line.group, line.preset, settings, &reason)) recoveryErrors.append(reason);
        }
        if (!recoveryErrors.isEmpty())
            failure += QStringLiteral("; restoring configuration failed: %1").arg(recoveryErrors.join(QStringLiteral("; ")));
        return editError(error, failure);
    }

    // The values are checked against the cfg in editConfigGroups
    bool HardwareRuntime::presetSettingsForEdit(const QList<ConfigSetting>& settings, QString* error) const
    {
        if (settings.isEmpty()) return editError(error, QStringLiteral("Select at least one property"));
        for (qsizetype index = 0; index < settings.size(); ++index)
        {
            const auto& setting = settings[index];
            if (!propertyDeviceForDevice(setting.device))
                return editError(error, QStringLiteral("Unknown device %1").arg(setting.device));
            for (qsizetype previous = 0; previous < index; ++previous)
                if (settings[previous].device == setting.device && settings[previous].property == setting.property)
                    return editError(error, QStringLiteral("Property selected twice: %1.%2")
                                     .arg(setting.device, setting.property));
        }
        return true;
    }

    bool HardwareRuntime::createConfigGroup(const QString& group, const QList<ConfigSetting>& properties,
                                            QString* error)
    {
        const QString name = group.trimmed();
        if (!validName(name)) return editError(error, QStringLiteral("Invalid group name"));
        if (!presetSettingsForEdit(properties, error)) return false;
        return editConfigGroups({name}, [&](auto& document, QString* reason)
        {
            if (hasGroup(document, name)) return editError(reason, QStringLiteral("Group already exists: %1").arg(name));
            document.addConfigGroup(name);
            document.setPreset(name, QStringLiteral("Default"), properties);
            return true;
        }, error);
    }

    bool HardwareRuntime::removeConfigGroup(const QString& group, QString* error)
    {
        const QString name = group.trimmed();
        return editConfigGroups({name}, [&](auto& document, QString* reason)
        {
            if (!hasGroup(document, name)) return editError(reason, QStringLiteral("No group %1").arg(name));
            document.removeConfigGroup(name);
            return true;
        }, error);
    }

    bool HardwareRuntime::renameConfigGroup(const QString& group, const QString& newGroup, QString* error)
    {
        const QString name = group.trimmed(), next = newGroup.trimmed();
        if (!validName(next)) return editError(error, QStringLiteral("Invalid group name"));
        return editConfigGroups({name, next}, [&](auto& document, QString* reason)
        {
            if (!hasGroup(document, name)) return editError(reason, QStringLiteral("No group %1").arg(name));
            if (hasGroup(document, next)) return editError(reason, QStringLiteral("Group already exists: %1").arg(next));
            document.renameConfigGroup(name, next);
            return true;
        }, error);
    }

    bool HardwareRuntime::setConfigPreset(const QString& group, const QString& preset,
                                         const std::vector<ConfigSetting>& settings, QString* error)
    {
        const QString name = group.trimmed(), presetName = preset.trimmed();
        if (!validName(presetName)) return editError(error, QStringLiteral("Invalid preset name"));
        const QList<ConfigSetting> rows(settings.cbegin(), settings.cend());
        if (!presetSettingsForEdit(rows, error)) return false;
        return editConfigGroups({name}, [&](auto& document, QString* reason)
        {
            if (!hasGroup(document, name)) return editError(reason, QStringLiteral("No group %1").arg(name));
            document.setPreset(name, presetName, rows);
            return true;
        }, error);
    }

    bool HardwareRuntime::removeConfigPreset(const QString& group, const QString& preset, QString* error)
    {
        const QString name = group.trimmed(), presetName = preset.trimmed();
        return editConfigGroups({name}, [&](auto& document, QString* reason)
        {
            if (!hasPreset(document, name, presetName))
                return editError(reason, QStringLiteral("No preset %1 in group %2").arg(presetName, name));
            document.removePreset(name, presetName);
            if (!hasGroup(document, name)) document.addConfigGroup(name);
            return true;
        }, error);
    }

    bool HardwareRuntime::renameConfigPreset(const QString& group, const QString& preset,
                                            const QString& newPreset, QString* error)
    {
        const QString name = group.trimmed(), old = preset.trimmed(), next = newPreset.trimmed();
        if (!validName(next)) return editError(error, QStringLiteral("Invalid preset name"));
        return editConfigGroups({name}, [&](auto& document, QString* reason)
        {
            if (!hasPreset(document, name, old))
                return editError(reason, QStringLiteral("No preset %1 in group %2").arg(old, name));
            if (hasPreset(document, name, next))
                return editError(reason, QStringLiteral("Preset already exists: %1").arg(next));
            document.renamePreset(name, old, next);
            return true;
        }, error);
    }

    bool HardwareRuntime::setConfigGroupProperties(const QString& group, const QList<ConfigSetting>& properties,
                                                  QString* error)
    {
        const QString name = group.trimmed();
        const QList<ConfigSetting>& selected = properties;
        if (!presetSettingsForEdit(selected, error)) return false;
        return editConfigGroups({name}, [&](auto& document, QString* reason)
        {
            for (const auto& current : document.configGroups())
            {
                if (current.name != name) continue;
                if (current.presets.isEmpty()) document.setPreset(name, QStringLiteral("Default"), selected);
                for (const auto& preset : current.presets)
                {
                    auto rows = selected;
                    for (auto& row : rows)
                        for (const auto& previous : preset.settings)
                            if (row.device == previous.device && row.property == previous.property)
                            {
                                row.value = previous.value;
                                break;
                            }
                    document.setPreset(name, preset.name, rows);
                }
                return true;
            }
            return editError(reason, QStringLiteral("No group %1").arg(name));
        }, error);
    }

    // Micro-Manager has applied its startup settings while it loaded
    void HardwareRuntime::applyStartupSettings()
    {
        QString error;
        if (!applyScopeOneLines(m_scopeOne.startupSettings(), &error))
        {
            qWarning().noquote() << QStringLiteral("Startup settings failed: %1").arg(error);
        }
        m_microManager->applyRoles(m_microManager->readConfiguration(m_configurationPath, nullptr));
        // A role with several devices of its kind and none named in the cfg stays empty, and the stage
        // positions or the shutter of that role are then left out, so the load says so
        const std::pair<const char*, HardwareDeviceKind> roles[] = {
            {"XYStage", HardwareDeviceKind::XYStage}, {"Focus", HardwareDeviceKind::ZStage},
            {"Shutter", HardwareDeviceKind::Shutter}, {"AutoFocus", HardwareDeviceKind::AutoFocus}};
        for (const auto& [role, kind] : roles)
        {
            const auto devices = m_registry.devices();
            const auto count = std::count_if(devices.cbegin(), devices.cend(),
                                             [kind](const HardwareDeviceDescriptor& d) { return d.kind == kind; });
            const QString name = QLatin1String(role);
            const QString configured = name == QLatin1String("XYStage") ? m_xyStageRole
                                     : name == QLatin1String("Focus") ? m_focusRole
                                     : name == QLatin1String("Shutter") ? m_shutterRole : m_autofocusRole;
            if (count > 1 && configured.isEmpty() && m_microManager->role(name).isEmpty())
            {
                qWarning().noquote() << QStringLiteral("Several devices can take the %1 role and the cfg names "
                                                       "none: set Property,Core,%1,<device id>").arg(name);
            }
        }
    }

    // Runs off the GUI thread, as the ScopeOne devices are set over their DriverHosts. The previews
    // are stopped on the GUI thread before, as stopping them here raced with the registry and the
    // frame delivery of the GUI thread. The configuration path is cleared by then, so the values
    // are checked against the limits of the cfg they come from: the Micro-Manager preset is
    // skipped as a whole when one of its values leaves a limit, and a ScopeOne line on its own.
    void HardwareRuntime::applyShutdownSettings()
    {
        QList<HardwareConfiguration::Limit> limits;
        {
            QReadLocker locker(&m_limitsLock);
            limits = m_shutdownLimits;
        }
        const auto outOfRange = [&limits](const QString& device, const QString& property, const QString& value)
        {
            for (const HardwareConfiguration::Limit& entry : limits)
            {
                // A limit on Z holds Position of the same device as well, as at load; matching the name
                // alone let a Shutdown Position move a Z stage past its limit
                if (entry.device == device
                    && (entry.property == property
                        || (entry.property == QLatin1String("Z") && property == QLatin1String("Position"))))
                {
                    bool number = false;
                    const double x = value.toDouble(&number);
                    return !number || x < entry.min || x > entry.max || !std::isfinite(x);
                }
            }
            return false;
        };

        bool presetInRange = true;
        for (const ConfigSetting& setting : m_microManager->configSettings(QStringLiteral("System"),
                                                                           QStringLiteral("Shutdown")))
        {
            if (outOfRange(setting.device, setting.property, setting.value))
            {
                qWarning().noquote() << QStringLiteral("System/Shutdown is not applied: %1 %2 = %3 leaves its limit")
                                            .arg(setting.device, setting.property, setting.value);
                presetInRange = false;
                break;
            }
        }
        if (presetInRange)
        {
            m_microManager->applyShutdownPreset();
        }

        QList<ScopeOneConfigGroupLine> lines;
        for (const ScopeOneConfigGroupLine& line : m_scopeOne.shutdownSettings())
        {
            if (outOfRange(line.label, line.property, line.value))
            {
                qWarning().noquote() << QStringLiteral("Shutdown setting %1 %2 = %3 is not applied, as it leaves its limit")
                                            .arg(line.label, line.property, line.value);
                continue;
            }
            lines.append(line);
        }
        QString error;
        if (!applyScopeOneLines(lines, &error))
        {
            qWarning().noquote() << QStringLiteral("Shutdown settings failed: %1").arg(error);
        }
    }

    bool HardwareRuntime::anyCameraRunning() const
    {
        const QList<HardwareDeviceDescriptor> devices = m_registry.devices();
        return std::any_of(devices.cbegin(), devices.cend(), [this](const HardwareDeviceDescriptor& device)
        {
            return device.kind == HardwareDeviceKind::Camera && isPreviewRunning(device.deviceId);
        });
    }

    // The device of a role. Micro-Manager holds one of its devices, which presets may change, as a
    // channel that switches the shutter. A ScopeOne device comes from the cfg. Otherwise the only
    // device of the kind takes the role. The first of several in the order of their ids took it
    // before, so adding a device could move the role to another one; with several the cfg names it.
    QString HardwareRuntime::roleDevice(const QString& role, const QString& configured, HardwareDeviceKind kind) const
    {
        QString id = m_microManager->role(role);
        if (id.isEmpty()) id = configured;
        if (id.isEmpty())
        {
            for (const HardwareDeviceDescriptor& device : m_registry.devices())
            {
                if (device.kind != kind) continue;
                if (!id.isEmpty()) return {};
                id = device.deviceId;
            }
            return id;
        }
        return m_registry.device(id).kind == kind ? id : QString{};
    }

    bool HardwareRuntime::setDefaultShutterOpen(bool open, QString* errorMessage)
    {
        if (open && refusedByHalt(errorMessage)) return false;
        QString shutter;
        const bool ok = forward(configuredShutter(&shutter), "No shutter lights the cameras", errorMessage,
                       [&](Shutter& provider) { return provider.setShutterOpen(shutter, open, errorMessage); });
        // The halt may have closed the shutter just before this opened it
        if (open && runHalted()) lightsOff();
        return ok;
    }

    QString HardwareRuntime::defaultShutter() const
    {
        QString shutter;
        configuredShutter(&shutter);
        return shutter;
    }

    Shutter* HardwareRuntime::configuredShutter(QString* deviceId) const
    {
        *deviceId = roleDevice(QStringLiteral("Shutter"), m_shutterRole, HardwareDeviceKind::Shutter);
        return deviceId->isEmpty() ? nullptr : shutterForDevice(*deviceId);
    }

    Autofocus* HardwareRuntime::configuredAutofocus(QString* deviceId) const
    {
        *deviceId = roleDevice(QStringLiteral("AutoFocus"), m_autofocusRole, HardwareDeviceKind::AutoFocus);
        return deviceId->isEmpty() ? nullptr : dynamic_cast<Autofocus*>(m_registry.providerForDevice(*deviceId).get());
    }

    void HardwareRuntime::setConfigurationPath(const QString& path)
    {
        m_configurationPath = path;
        applyRoles(path.isEmpty() ? HardwareConfiguration{} : m_microManager->readConfiguration(path, nullptr));
    }

    void HardwareRuntime::applyRoles(const HardwareConfiguration& document)
    {
        m_cameraRole = document.role(QStringLiteral("Camera"));
        m_xyStageRole = document.role(QStringLiteral("XYStage"));
        m_focusRole = document.role(QStringLiteral("Focus"));
        m_shutterRole = document.role(QStringLiteral("Shutter"));
        m_autofocusRole = document.role(QStringLiteral("AutoFocus"));
        m_channelGroupRole = document.role(QStringLiteral("ChannelGroup"));
        m_autoShutter = document.role(QStringLiteral("AutoShutter")) != QStringLiteral("0");
        m_lightBudgetS = document.lightBudgetS();
        m_watchdogS = document.watchdogS();
        m_pixelSizes = document.pixelSizes();
        m_focusDirections = document.focusDirections();
        QWriteLocker locker(&m_limitsLock);
        m_limits = document.limits();
        if (!m_configurationPath.isEmpty())
        {
            m_shutdownLimits = m_limits;
        }
    }

    QList<HardwareConfiguration::Limit> HardwareRuntime::limits() const
    {
        QReadLocker locker(&m_limitsLock);
        return m_limits;
    }

    std::optional<HardwareConfiguration::Limit> HardwareRuntime::limit(const QString& device,
                                                                       const QString& property) const
    {
        QReadLocker locker(&m_limitsLock);
        for (const HardwareConfiguration::Limit& entry : m_limits)
        {
            if (entry.device == device && entry.property == property)
            {
                return entry;
            }
        }
        return std::nullopt;
    }

    bool HardwareRuntime::checkLimit(const QString& device, const QString& property, double value,
                                     QString* errorMessage) const
    {
        const auto range = limit(device, property);
        if (!range || (value >= range->min && value <= range->max))
        {
            return true;
        }
        if (errorMessage)
        {
            const HardwareDeviceKind kind = m_registry.device(device).kind;
            const bool axis = (kind == HardwareDeviceKind::XYStage || kind == HardwareDeviceKind::ZStage)
                && (property == QStringLiteral("X") || property == QStringLiteral("Y") || property == QStringLiteral("Z"));
            const QString unit = axis ? QStringLiteral(" µm")
                : kind == HardwareDeviceKind::Camera && property == QStringLiteral("Exposure") ? QStringLiteral(" ms")
                : QString{};
            const bool below = value < range->min;
            *errorMessage = QStringLiteral("%1 %2%3 is %4 the limit %5%3 of %6")
                                .arg(property, QString::number(value), unit,
                                     below ? QStringLiteral("below") : QStringLiteral("above"),
                                     QString::number(below ? range->min : range->max), device);
        }
        return false;
    }

    bool HardwareRuntime::checkPropertyLimit(const QString& device, const QString& property, const QString& value,
                                             QString* errorMessage) const
    {
        if (!limit(device, property))
        {
            return true;
        }
        bool number = false;
        const double x = value.toDouble(&number);
        if (!number)
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("%1 %2 of %3 is not a number, and %1 has a limit")
                                    .arg(property, value, device);
            }
            return false;
        }
        return checkLimit(device, property, x, errorMessage);
    }

    bool HardwareRuntime::checkXYLimit(const QString& device, double x, double y, QString* errorMessage) const
    {
        return checkLimit(device, QStringLiteral("X"), x, errorMessage)
            && checkLimit(device, QStringLiteral("Y"), y, errorMessage);
    }

    // The values follow buildAcquisitionEvents: the Z of an image is the focus of its position plus
    // its Z position plus the offset of its channel, and a channel outside the Z stack images the
    // middle Z position only
    bool HardwareRuntime::checkPlanLimits(const ExperimentPlan& plan, QString* errorMessage) const
    {
        std::vector<ChannelSetting> channels = plan.channels;
        if (channels.empty())
        {
            channels.push_back({});
        }
        // An event takes the exposure of its channel, else that of the plan, on the cameras of the channel.
        // Checking the plan exposure on every camera refused plans whose channels never use it.
        for (const ChannelSetting& channel : channels)
        {
            const double exposureMs = channel.exposureMs > 0.0 ? channel.exposureMs : plan.exposureMs;
            const QStringList cameras = channel.cameraId.isEmpty() ? plan.cameraIds : QStringList{channel.cameraId};
            for (const QString& camera : cameras)
            {
                if (exposureMs > 0.0 && !checkLimit(camera, QStringLiteral("Exposure"), exposureMs, errorMessage))
                {
                    return false;
                }
            }
        }
        for (const ChannelSetting& channel : plan.channels)
        {
            for (const ConfigSetting& setting : configSettings(channelGroupOf(plan, channel), channel.preset))
            {
                if (!checkPropertyLimit(setting.device, setting.property, setting.value, errorMessage))
                {
                    return false;
                }
            }
        }
        const QString stage = defaultXYStage();
        for (const QPointF& position : plan.positions)
        {
            if (!checkXYLimit(stage, position.x(), position.y(), errorMessage))
            {
                return false;
            }
        }

        const QString focus = defaultZStage();
        if (!limit(focus, QStringLiteral("Z")))
        {
            return true;
        }
        const int positionCount = static_cast<int>(std::max<std::size_t>(plan.positions.size(), 1));
        const int middle = middleZIndex(plan);
        for (int index = 0; index < positionCount; ++index)
        {
            for (const ChannelSetting& channel : channels)
            {
                for (int slice = 0; slice < static_cast<int>(std::max<std::size_t>(plan.zPositions.size(), 1)); ++slice)
                {
                    if (!channel.zStack && slice != middle)
                    {
                        continue;
                    }
                    // An offset from the focus at the start is checked by the acquisition thread, which
                    // reads that focus; reading it here blocked the GUI thread
                    const EventFocus target = eventFocus(plan, index, slice, plan.channels.empty() ? nullptr : &channel);
                    if (target.hasZ && !checkLimit(focus, QStringLiteral("Z"), target.z, errorMessage))
                    {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    bool HardwareRuntime::hasAutofocus() const
    {
        QString device;
        return configuredAutofocus(&device) != nullptr;
    }

    bool HardwareRuntime::runAutofocus(QString* errorMessage)
    {
        return logged(QStringLiteral("autofocus"), {}, errorMessage, [&](QString* errorMessage)
        {
            QString device;
            return forward(configuredAutofocus(&device), "Autofocus is not available", errorMessage,
                           [&](Autofocus& provider) { return provider.runAutofocus(device, errorMessage); });
        });
    }

    bool HardwareRuntime::isContinuousFocusEnabled() const
    {
        QString device;
        Autofocus* provider = configuredAutofocus(&device);
        return provider && provider->isContinuousFocusEnabled(device);
    }

    bool HardwareRuntime::isContinuousFocusLocked() const
    {
        QString device;
        Autofocus* provider = configuredAutofocus(&device);
        return provider && provider->isContinuousFocusLocked(device);
    }

    bool HardwareRuntime::enableContinuousFocus(bool enable, QString* errorMessage)
    {
        return logged(QStringLiteral("enable_continuous_focus"), {{QStringLiteral("enable"), enable}},
                      errorMessage, [&](QString* errorMessage)
        {
            QString device;
            return forward(configuredAutofocus(&device), "Autofocus is not available", errorMessage,
                           [&](Autofocus& provider) { return provider.enableContinuousFocus(device, enable, errorMessage); });
        });
    }

    int HardwareRuntime::focusDirection(const QString& focusDevice) const
    {
        return m_focusDirections.value(focusDevice, 0);
    }

    long HardwareRuntime::focusSequenceCapacity(const QString& focusDevice) const
    {
        ZStage* provider = zStageForDevice(focusDevice);
        return provider ? provider->stageSequenceCapacity(focusDevice) : 0;
    }

    bool HardwareRuntime::startFocusSequence(const QString& focusDevice,
                                             const std::vector<double>& positions,
                                             QString* errorMessage)
    {
        QJsonArray zPositions;
        for (const double position : positions)
        {
            zPositions.append(position);
        }
        return logged(QStringLiteral("start_focus_sequence"),
                      {{QStringLiteral("device"), focusDevice}, {QStringLiteral("positions"), zPositions}},
                      errorMessage, [&](QString* errorMessage)
        {
            for (const double position : positions)
            {
                if (!checkLimit(focusDevice, QStringLiteral("Z"), position, errorMessage))
                {
                    return false;
                }
            }
            return forward(zStageForDevice(focusDevice), "Z stage provider not available", errorMessage,
                           [&](ZStage& provider)
                           {
                               return provider.startStageSequence(focusDevice, positions, errorMessage);
                           });
        });
    }

    void HardwareRuntime::stopFocusSequence(const QString& focusDevice)
    {
        if (ZStage* provider = zStageForDevice(focusDevice))
        {
            provider->stopStageSequence(focusDevice);
        }
    }

    long HardwareRuntime::propertySequenceCapacity(const QString& device, const QString& property) const
    {
        Device* provider = propertyDeviceForDevice(device);
        return provider ? provider->propertySequenceCapacity(device, property) : 0;
    }

    // Nothing stays armed when one of the sequences fails
    bool HardwareRuntime::startPropertySequences(const std::vector<PropertySequence>& sequences,
                                                 QString* errorMessage)
    {
        QJsonArray loggedSequences;
        for (const PropertySequence& sequence : sequences)
        {
            loggedSequences.append(QJsonObject{{QStringLiteral("device"), sequence.device},
                                       {QStringLiteral("property"), sequence.property},
                                       {QStringLiteral("values"), QJsonArray::fromStringList(
                                            QStringList(sequence.values.begin(), sequence.values.end()))}});
        }
        return logged(QStringLiteral("start_property_sequences"), {{QStringLiteral("sequences"), loggedSequences}},
                      errorMessage, [&](QString* errorMessage)
        {
            for (const PropertySequence& sequence : sequences)
            {
                for (const QString& value : sequence.values)
                {
                    if (!checkPropertyLimit(sequence.device, sequence.property, value, errorMessage))
                    {
                        return false;
                    }
                }
            }
            for (std::size_t index = 0; index < sequences.size(); ++index)
            {
                const PropertySequence& sequence = sequences[index];
                Device* provider = propertyDeviceForDevice(sequence.device);
                const QStringList values(sequence.values.begin(), sequence.values.end());
                if (!provider || !provider->startPropertySequence(sequence.device, sequence.property, values, errorMessage))
                {
                    stopPropertySequences({sequences.begin(), sequences.begin() + static_cast<std::ptrdiff_t>(index)});
                    return false;
                }
            }
            return true;
        });
    }

    void HardwareRuntime::stopPropertySequences(const std::vector<PropertySequence>& sequences)
    {
        for (const PropertySequence& sequence : sequences)
        {
            if (Device* provider = propertyDeviceForDevice(sequence.device))
            {
                provider->stopPropertySequence(sequence.device, sequence.property);
            }
        }
    }

    QString HardwareRuntime::microManagerVersion()
    {
        return MicroManagerProvider::coreVersion();
    }

    std::optional<HardwareConfiguration::PixelSize> HardwareRuntime::pixelSizePreset(const QString& cameraId) const
    {
        const QString camera = cameraId.trimmed();
        for (const HardwareConfiguration::PixelSize& preset : m_pixelSizes)
        {
            const bool holds = std::all_of(preset.settings.cbegin(), preset.settings.cend(), [&](const ConfigSetting& s)
            {
                if (s.device == HardwareConfiguration::coreDevice() && s.property == QStringLiteral("Camera"))
                {
                    return s.value == camera;
                }
                return const_cast<HardwareRuntime*>(this)->getProperty(s.device, s.property, true) == s.value;
            });
            if (holds)
            {
                return preset;
            }
        }
        return std::nullopt;
    }

    double HardwareRuntime::pixelScale(const QString& cameraId) const
    {
        const QString camera = cameraId.trimmed();
        int binning = 1;
        if (m_registry.device(camera).providerId == m_microManager->descriptor().id)
        {
            binning = m_microManager->binning(camera);
        }
        else if (Camera* const provider = cameraForDevice(camera))
        {
            provider->getBinning(camera, binning);
        }
        return binning / m_microManager->magnification();
    }

    double HardwareRuntime::pixelSizeUm(const QString& cameraId) const
    {
        const auto preset = pixelSizePreset(cameraId);
        return preset ? preset->pixelSizeUm * pixelScale(cameraId) : 0.0;
    }

    std::optional<std::array<double, 6>> HardwareRuntime::pixelSizeAffine(const QString& cameraId) const
    {
        const auto preset = pixelSizePreset(cameraId);
        if (!preset || !preset->affine)
        {
            return std::nullopt;
        }
        std::array<double, 6> affine = *preset->affine;
        const double scale = pixelScale(cameraId);
        for (const int i : {0, 1, 3, 4})
        {
            affine[i] *= scale;
        }
        return affine;
    }

    bool HardwareRuntime::setPixelSize(const QString& cameraId, double pixelSizeUm,
                                       const std::optional<std::array<double, 4>>& affine, const QString& group,
                                       const QString& name, QString* errorMessage)
    {
        const QString camera = cameraId.trimmed();
        const QString presetName = name.trimmed();
        if (!presetName.isEmpty() && !HardwareConfiguration::isValidField(presetName))
            return editError(errorMessage, QStringLiteral("Invalid preset name"));
        if (m_configurationPath.isEmpty()) return editError(errorMessage, QStringLiteral("No configuration file is loaded"));
        QString error;
        auto document = m_microManager->readConfiguration(m_configurationPath, &error);
        if (!error.isEmpty()) return editError(errorMessage, error);
        auto preset = pixelSizePreset(camera);
        if (pixelSizeUm == 0.0)
        {
            if (!preset) return true;
            document.removePixelSize(preset->name);
        }
        else
        {
            if (!preset)
            {
                // Named after the preset of the group as Micro-Manager names them after the objective,
                // with the camera in front when another camera has that name already
                preset = HardwareConfiguration::PixelSize{camera, {{HardwareConfiguration::coreDevice(),
                                                                    QStringLiteral("Camera"), camera}}};
                if (!group.trimmed().isEmpty())
                {
                    const QString current = currentConfig(group.trimmed());
                    if (current.isEmpty())
                        return editError(errorMessage, QStringLiteral("Group %1 has no current preset").arg(group));
                    for (const ConfigSetting& setting : configSettings(group.trimmed(), current))
                        preset->settings.append(setting);
                    const bool taken = std::any_of(m_pixelSizes.cbegin(), m_pixelSizes.cend(),
                                                   [&](const auto& p) { return p.name == current; });
                    preset->name = taken ? camera + QLatin1Char(' ') + current : current;
                }
            }
            if (!presetName.isEmpty() && presetName != preset->name)
            {
                if (std::any_of(m_pixelSizes.cbegin(), m_pixelSizes.cend(),
                                [&](const auto& p) { return p.name == presetName; }))
                    return editError(errorMessage, QStringLiteral("Preset already exists: %1").arg(presetName));
                document.removePixelSize(preset->name);
                preset->name = presetName;
            }
            const double scale = pixelScale(camera);
            const double previous = preset->pixelSizeUm;
            preset->pixelSizeUm = pixelSizeUm / scale;
            if (affine)
            {
                preset->affine = std::array<double, 6>{(*affine)[0] / scale, (*affine)[1] / scale, 0.0,
                                                       (*affine)[2] / scale, (*affine)[3] / scale, 0.0};
            }
            else if (preset->affine && previous > 0.0)
            {
                // A size typed in keeps the rotation the calibration measured
                for (const int i : {0, 1, 3, 4})
                    (*preset->affine)[i] *= preset->pixelSizeUm / previous;
            }
            document.setPixelSize(*preset);
        }
        if (!m_microManager->writeConfiguration(document, m_configurationPath, errorMessage)) return false;
        m_pixelSizes = document.pixelSizes();
        return true;
    }

    // The camera from the property snapshot that a recording takes anyway, by the names that
    // Micro-Manager gives the properties, and from the binning and gain of the driver SDK. Reading
    // the camera again made blocking DriverHost calls on the GUI thread at every recording start.
    CameraSettings HardwareRuntime::cameraSettings(const QString& cameraId, const QJsonObject& properties) const
    {
        const QString camera = cameraId.trimmed();
        const auto number = [&properties](const QString& name) -> std::optional<double>
        {
            bool ok = false;
            const double value = properties.value(name).toString().toDouble(&ok);
            return ok && std::isfinite(value) ? std::optional<double>(value) : std::nullopt;
        };
        CameraSettings settings;
        settings.exposureMs = number(QStringLiteral("Exposure")).value_or(0.0);
        settings.gain = number(QStringLiteral("Gain"));
        settings.offset = number(QStringLiteral("Offset"));
        settings.model = properties.value(QStringLiteral("CameraName")).toString();
        settings.serialNumber = properties.value(QStringLiteral("CameraID")).toString();
        // Cameras name their binning "2" or "2x2"
        settings.binning = properties.value(QStringLiteral("Binning")).toString().section(QLatin1Char('x'), 0, 0).toInt();
        if (m_registry.device(camera).providerId == m_microManager->descriptor().id)
        {
            return settings;
        }
        if (Camera* const provider = cameraForDevice(camera))
        {
            if (settings.binning <= 0)
            {
                provider->getBinning(camera, settings.binning);
            }
            if (double gain = 0.0; !settings.gain && provider->getGain(camera, gain))
            {
                settings.gain = gain;
            }
        }
        return settings;
    }

    QStringList HardwareRuntime::deviceAdapterSearchPaths() const
    {
        return m_microManager->adapterSearchPaths();
    }

    void HardwareRuntime::setDeviceAdapterSearchPaths(const QStringList& paths)
    {
        m_microManager->setAdapterSearchPaths(paths);
    }

    // Micro-Manager loads first, then its cameras start in their DriverHosts and the ScopeOne
    // devices in theirs. The devices that failed of both count together.
    bool HardwareRuntime::loadConfiguration(const QString& configPath, ConfigurationLoadResult& result,
                                            QString& errorMessage)
    {
        result = {};
        MicroManagerProvider::LoadResult loaded;
        if (!m_microManager->loadConfiguration(configPath, loaded, errorMessage))
        {
            QString cleanupError;
            if (!m_microManager->unloadDevices(&cleanupError))
            {
                errorMessage = QStringLiteral("%1; cleanup failed: %2").arg(errorMessage, cleanupError);
            }
            return false;
        }
        result.failedCameras = m_microManager->startCameras(loaded.cameras);
        const ScopeOneProvider::LoadResult scopeOne = m_scopeOne.load(configPath);
        for (const MicroManagerCameraSetup& camera : std::as_const(loaded.cameras))
        {
            const bool started = !result.failedCameras.contains(camera.cameraId);
            for (HardwareDeviceDescriptor& device : loaded.devices)
            {
                if (device.deviceId == camera.cameraId)
                {
                    device.state = started ? HardwareDeviceState::Initialized : HardwareDeviceState::Faulted;
                }
            }
            if (started)
            {
                result.cameraIds.append(camera.cameraId);
            }
        }
        result.failedDevices = loaded.failedDevices + result.failedCameras + scopeOne.failedDevices;
        result.successCount = loaded.successCount + scopeOne.successCount;
        result.failCount = loaded.failCount + static_cast<int>(result.failedCameras.size())
            + static_cast<int>(scopeOne.failedDevices.size());
        result.skippedCameraCount = loaded.skippedCameraCount;
        result.foundCamera = loaded.foundCamera;
        result.devices = loaded.devices;
        if (result.failedCameras.isEmpty())
        {
            m_microManager->setDevices(loaded.devices);
        }
        return true;
    }

    bool HardwareRuntime::registerLoadedDevices()
    {
        for (const DevicePtr& device : m_scopeOne.devices())
        {
            if (!registerProvider(device))
            {
                clearLoadedDevices();
                return false;
            }
        }
        if (!registerProvider(m_microManager))
        {
            clearLoadedDevices();
            return false;
        }
        return true;
    }

    QList<DevicePtr> HardwareRuntime::takeDriverHosts()
    {
        QList<DevicePtr> hosts = m_microManager->takeCameras();
        for (const DevicePtr& device : m_scopeOne.takeDevices())
        {
            unregisterProvider(device->descriptor().id);
            hosts.append(device);
        }
        return hosts;
    }

    // Micro-Manager stays registered without devices, as the runtime owns it for its lifetime.
    // The ScopeOne devices leave with their DriverHosts in takeDriverHosts.
    void HardwareRuntime::clearLoadedDevices()
    {
        m_microManager->setDevices({});
        registerProvider(m_microManager);
    }

    void HardwareRuntime::stopAllPreviews()
    {
        for (const HardwareProviderDescriptor& descriptor : m_registry.providers())
        {
            stopPreviewForProvider(descriptor.id);
        }
    }

    bool HardwareRuntime::unloadDevices(QString* errorMessage)
    {
        return m_microManager->unloadDevices(errorMessage);
    }

    // Removes the drivers. Micro-Manager stays registered, as the runtime owns it for its lifetime.
    void HardwareRuntime::clear()
    {
        for (const HardwareProviderDescriptor& descriptor : m_registry.providers())
        {
            if (descriptor.id == m_microManager->descriptor().id)
            {
                stopCameras(m_registry, descriptor.id);
                continue;
            }
            unregisterProvider(descriptor.id);
        }
    }

    bool HardwareRuntime::registerProvider(const DevicePtr& provider)
    {
        if (!provider)
        {
            return false;
        }
        const HardwareProviderDescriptor descriptor = provider->descriptor();
        const DevicePtr previous = m_registry.provider(descriptor.id);
        if (previous && previous != provider)
        {
            return false;
        }
        auto* cameraProvider = dynamic_cast<Camera*>(provider.get());
        auto* xyStageProvider = dynamic_cast<XYStage*>(provider.get());
        auto* zStageProvider = dynamic_cast<ZStage*>(provider.get());
        auto* shutterProvider = dynamic_cast<Shutter*>(provider.get());
        auto* stateProvider = dynamic_cast<StateDevice*>(provider.get());
        const QList<HardwareDeviceDescriptor> providerDevices = provider->devices();
        for (const HardwareDeviceDescriptor& device : providerDevices)
        {
            const bool supported =
                (device.kind != HardwareDeviceKind::Camera || cameraProvider)
                && (device.kind != HardwareDeviceKind::XYStage || xyStageProvider)
                && (device.kind != HardwareDeviceKind::ZStage || zStageProvider)
                && (device.kind != HardwareDeviceKind::Shutter || shutterProvider)
                && (device.kind != HardwareDeviceKind::State || stateProvider)
                && (device.kind != HardwareDeviceKind::AutoFocus
                    || dynamic_cast<Autofocus*>(provider.get()));
            if (!supported)
            {
                return false;
            }
        }
        if (!m_registry.registerProvider(provider, descriptor, providerDevices))
        {
            return false;
        }
        if (auto* frameSource = dynamic_cast<CameraFrameSource*>(provider.get()))
        {
            // The cameras of a newly registered provider start in the live view mode
            QStringList cameraIds;
            for (const HardwareDeviceDescriptor& device : providerDevices)
            {
                if (device.kind == HardwareDeviceKind::Camera)
                {
                    cameraIds.append(device.deviceId);
                }
            }
            m_frameDelivery.removeCameras(cameraIds);
            frameSource->setFrameDelivery(&m_frameDelivery);
        }
        if (auto* notifier = dynamic_cast<PropertyNotifier*>(provider.get()))
        {
            notifier->setPropertySink([this](const QString& deviceId, const QString& name, const QString& value)
            {
                {
                    QMutexLocker locker(&m_exposingMutex);
                    m_knownProperties.insert(deviceId.trimmed() + QLatin1Char('\n') + name, value);
                }
                emit propertyChanged(deviceId, name, value);
            });
        }
        if (cameraProvider)
        {
            cameraProvider->setPreviewStateSink([this](bool)
            {
                const auto publishState = [this]()
                {
                    const bool running = anyCameraRunning();
                    // The shutter follows the cameras both ways, as MMCore opens it when a sequence
                    // starts and closes it when one stops, so a camera that restarts its live view
                    // around a change of the exposure opens it again. It moves only when the
                    // cameras start or all stop, so another camera starting while one runs does
                    // not reopen a shutter that an acquisition has closed.
                    if (running != m_camerasRunning)
                    {
                        m_camerasRunning = running;
                        if (m_autoShutter && !m_shutterHeldByAcquisition) setDefaultShutterOpen(running);
                    }
                    emit previewStateChanged(running);
                };
                if (QThread::currentThread() == thread()) publishState();
                else QMetaObject::invokeMethod(this, publishState, Qt::QueuedConnection);
            });
        }
        return true;
    }

    void HardwareRuntime::setShutterHeldByAcquisition(bool held)
    {
        m_shutterHeldByAcquisition = held;
        if (held)
        {
            return;
        }
        // The shutter moves only when the cameras start or all stop, so a camera whose live view
        // ran through the sequence stayed dark after it; the shutter is set to the cameras again
        QMetaObject::invokeMethod(this, [this]()
        {
            if (m_autoShutter && !m_shutterHeldByAcquisition) setDefaultShutterOpen(m_camerasRunning);
        }, Qt::QueuedConnection);
    }

    void HardwareRuntime::unregisterProvider(const QString& providerId)
    {
        detachCamera(m_registry, providerId);
        m_registry.unregisterProvider(providerId);
    }

    void HardwareRuntime::stopPreviewForProvider(const QString& providerId)
    {
        stopCameras(m_registry, providerId);
    }
}
