#include "internal/MicroManagerProvider.h"

#include "internal/DriverHostClient.h"

#include "internal/MicroManagerCalls.h"
#include "scopeone/Log.h"

#include <QDebug>
#include <QDir>
#include <QFuture>
#include <QJsonDocument>
#include <QtConcurrent/QtConcurrentRun>
#include <QHash>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

namespace scopeone::core::internal
{
    using namespace micromanager;

    MicroManagerProvider::MicroManagerProvider()
        : m_core(std::make_shared<CMMCore>())
    {
        // MMCore and the device adapters keep their own log, as in Micro-Manager, beside ScopeOne.log
        const QString directory = Log::directory();
        if (!directory.isEmpty())
        {
            const QString path = QDir(directory).filePath(QStringLiteral("CoreLog.txt"));
            try
            {
                m_core->setPrimaryLogFile(QDir::toNativeSeparators(path).toLocal8Bit().constData(), true);
                qInfo().noquote() << QStringLiteral("Micro-Manager log: %1").arg(QDir::toNativeSeparators(path));
            }
            catch (const CMMError& error)
            {
                qWarning().noquote() << QStringLiteral("Micro-Manager log %1 failed: %2")
                                            .arg(QDir::toNativeSeparators(path), QString::fromStdString(error.getMsg()));
            }
        }
    }

    MicroManagerProvider::~MicroManagerProvider()
    {
        m_core->registerCallback(nullptr);
    }

    QString MicroManagerProvider::coreVersion()
    {
        return QStringLiteral("%1.%2.%3")
            .arg(CMMCore::getMMCoreVersionMajor())
            .arg(CMMCore::getMMCoreVersionMinor())
            .arg(CMMCore::getMMCoreVersionPatch());
    }

    HardwareProviderDescriptor MicroManagerProvider::descriptor() const
    {
        return micromanager::descriptor();
    }

    QList<HardwareDeviceDescriptor> MicroManagerProvider::devices() const
    {
        QReadLocker locker(&m_camerasLock);
        return m_devices;
    }

    // The runtime sets the devices on the thread that loads the configuration, and registers them
    // on its own thread
    void MicroManagerProvider::setDevices(const QList<HardwareDeviceDescriptor>& devices)
    {
        QWriteLocker locker(&m_camerasLock);
        m_devices = devices;
        m_zStages.clear();
        for (const HardwareDeviceDescriptor& device : devices)
        {
            if (device.kind == HardwareDeviceKind::ZStage)
            {
                m_zStages.insert(device.deviceId);
            }
        }
    }

    bool MicroManagerProvider::isZStage(const QString& deviceId) const
    {
        QReadLocker locker(&m_camerasLock);
        return m_zStages.contains(deviceId.trimmed());
    }

    // Writing Position of a Z stage bypassed its Z limit, which is on the name Z, so Position is not
    // a property above the provider
    QString MicroManagerProvider::mmProperty(const QString& deviceId, const QString& name) const
    {
        const QLatin1String position(MM::g_Keyword_Position);
        if (!isZStage(deviceId))
        {
            return name;
        }
        if (name.trimmed() == QLatin1String("Z"))
        {
            return position;
        }
        return name.trimmed() == position ? QString{} : name;
    }

    QString MicroManagerProvider::scopeOneProperty(const QString& deviceId, const QString& name) const
    {
        return name.trimmed() == QLatin1String(MM::g_Keyword_Position) && isZStage(deviceId)
                   ? QStringLiteral("Z")
                   : name;
    }

    bool MicroManagerProvider::isScopeOneRole(const QString& group, const QString& preset,
                                              const ConfigSetting& setting) const
    {
        static const QStringList roles{QLatin1String(MM::g_Keyword_CoreCamera), QLatin1String(MM::g_Keyword_CoreShutter),
                                       QLatin1String(MM::g_Keyword_CoreFocus), QLatin1String(MM::g_Keyword_CoreXYStage),
                                       QLatin1String(MM::g_Keyword_CoreAutoFocus)};
        if (group != QLatin1String(MM::g_CFGGroup_System) || preset != QLatin1String(MM::g_CFGGroup_System_Startup)
            || setting.device != QLatin1String(MM::g_Keyword_CoreDevice) || !roles.contains(setting.property)
            || setting.value.isEmpty())
        {
            return false;
        }
        QReadLocker locker(&m_camerasLock);
        return std::none_of(m_devices.cbegin(), m_devices.cend(), [&](const HardwareDeviceDescriptor& device)
                            { return device.deviceId == setting.value; });
    }

    QString MicroManagerProvider::role(const QString& role) const
    {
        return orElse(QString{}, [&]
        {
            return QString::fromStdString(m_core->getProperty(MM::g_Keyword_CoreDevice, name8(role).c_str()));
        });
    }

    void MicroManagerProvider::applyRoles(const HardwareConfiguration& document)
    {
        // The runtime opens the shutter around the images itself, also for cameras in other
        // DriverHosts, so AutoShutter of MMCore is off
        QString error;
        if (!setProperty(QLatin1String(MM::g_Keyword_CoreDevice), QLatin1String(MM::g_Keyword_CoreAutoShutter),
                         QStringLiteral("0"), &error))
        {
            qWarning().noquote() << QStringLiteral("AutoShutter failed: %1").arg(error);
        }
        for (const char* role : {MM::g_Keyword_CoreShutter, MM::g_Keyword_CoreFocus, MM::g_Keyword_CoreXYStage,
                                 MM::g_Keyword_CoreAutoFocus})
        {
            if (document.namesScopeOneDevice(document.role(QLatin1String(role))))
            {
                setProperty(QLatin1String(MM::g_Keyword_CoreDevice), QLatin1String(role), QString{}, nullptr);
            }
        }
    }

    // A role that moved to a ScopeOne device is cleared, as MMCore had kept driving the earlier
    // Micro-Manager device beside the new one
    bool MicroManagerProvider::setRoles(const HardwareConfiguration& document, QString* errorMessage)
    {
        const QStringList labels = document.microManagerDeviceLabels();
        for (const char* role : {MM::g_Keyword_CoreCamera, MM::g_Keyword_CoreShutter, MM::g_Keyword_CoreFocus,
                                 MM::g_Keyword_CoreXYStage, MM::g_Keyword_CoreAutoFocus})
        {
            const QString value = document.role(QLatin1String(role));
            if (!setProperty(QLatin1String(MM::g_Keyword_CoreDevice), QLatin1String(role),
                             labels.contains(value) ? value : QString{}, errorMessage))
            {
                return false;
            }
        }
        applyRoles(document);
        return true;
    }

    HardwareConfiguration MicroManagerProvider::readConfiguration(const QString& path, QString* errorMessage) const
    {
        HardwareConfiguration document = HardwareConfiguration::read(path, errorMessage);
        QReadLocker locker(&m_camerasLock);
        for (const QString& stage : m_zStages)
        {
            document.renameMicroManagerProperty(stage, QLatin1String(MM::g_Keyword_Position), QStringLiteral("Z"));
        }
        return document;
    }

    bool MicroManagerProvider::writeConfiguration(const HardwareConfiguration& document, const QString& path,
                                                  QString* errorMessage) const
    {
        HardwareConfiguration file = document;
        {
            QReadLocker locker(&m_camerasLock);
            for (const QString& stage : m_zStages)
            {
                file.renameMicroManagerProperty(stage, QStringLiteral("Z"), QLatin1String(MM::g_Keyword_Position));
            }
        }
        return file.write(path, errorMessage);
    }

    QStringList MicroManagerProvider::startCameras(const QList<MicroManagerCameraSetup>& cameras)
    {
        if (cameras.size() == 1)
        {
            return startLocalCamera(cameras.first().cameraId) ? QStringList{} : QStringList{cameras.first().cameraId};
        }
        // Each DriverHost loads its camera on its own, which can take seconds, so they start
        // together
        QList<QFuture<DevicePtr>> hosts;
        for (const MicroManagerCameraSetup& setup : cameras)
        {
            hosts.append(QtConcurrent::run([setup]()
            {
                QString error;
                const QStringList arguments{
                    QStringLiteral("--micromanagerCamera"),
                    QString::fromUtf8(QJsonDocument(setup.toJson()).toJson(QJsonDocument::Compact))};
                DevicePtr host = startDriverHost(micromanager::descriptor().id, arguments, &error);
                if (!host)
                {
                    qWarning().noquote() << QStringLiteral("Failed to start the DriverHost of camera '%1': %2")
                                                .arg(setup.cameraId, error);
                }
                return host;
            }));
        }
        QStringList failed;
        for (qsizetype index = 0; index < cameras.size(); ++index)
        {
            const DevicePtr host = hosts[index].result();
            if (!host)
            {
                failed.append(cameras[index].cameraId);
                continue;
            }
            CameraEntry entry;
            entry.provider = host;
            entry.camera = dynamic_cast<Camera*>(host.get());
            entry.frameSource = dynamic_cast<CameraFrameSource*>(host.get());
            entry.camera->setPreviewStateSink(m_previewStateSink);
            dynamic_cast<PropertyNotifier*>(host.get())->setPropertySink(m_propertySink);
            entry.frameSource->setFrameDelivery(m_delivery);
            {
                QWriteLocker locker(&m_camerasLock);
                m_cameras.insert(cameras[index].cameraId, entry);
            }
            readBinning(cameras[index].cameraId);
        }
        return failed;
    }

    bool MicroManagerProvider::startLocalCamera(const QString& cameraId)
    {
        auto camera = std::make_shared<MicroManagerCamera>(m_core, cameraId, false);
        auto lastFrameIndex = std::make_shared<std::atomic<quint64>>(0);
        camera->setFrameSink([this, lastFrameIndex](const ImageFrame& frame)
        {
            CameraFrameDelivery* const delivery = m_delivery;
            if (!delivery)
            {
                return;
            }
            // The camera skips frames outside AllFrames mode, and their indices tell how many
            const quint64 previous = lastFrameIndex->exchange(frame.frameIndex);
            const quint64 acquired = previous == 0 || frame.frameIndex <= previous ? 1 : frame.frameIndex - previous;
            delivery->deliverFrames({frame}, acquired);
        });
        camera->setFrameFilter([this, cameraId]()
        {
            CameraFrameDelivery* const delivery = m_delivery;
            return !delivery || delivery->wantsLatestFrame(cameraId);
        });
        camera->setErrorSink([this](const QString& error)
        {
            if (CameraFrameDelivery* const delivery = m_delivery)
            {
                delivery->fail(error);
            }
        });
        camera->setPreviewStateSink(m_previewStateSink);
        CameraEntry entry;
        entry.provider = camera;
        entry.camera = camera.get();
        entry.local = camera;
        entry.lastFrameIndex = lastFrameIndex;
        {
            QWriteLocker locker(&m_camerasLock);
            m_cameras.insert(cameraId, entry);
        }
        readBinning(cameraId);
        return true;
    }

    QList<DevicePtr> MicroManagerProvider::takeCameras()
    {
        QMap<QString, CameraEntry> taken;
        {
            QWriteLocker locker(&m_camerasLock);
            taken.swap(m_cameras);
            m_binnings.clear();
        }
        QList<DevicePtr> providers;
        for (const CameraEntry& entry : std::as_const(taken))
        {
            entry.camera->setPreviewStateSink({});
            if (!entry.local) dynamic_cast<PropertyNotifier*>(entry.provider.get())->setPropertySink({});
            providers.append(entry.provider);
        }
        return providers;
    }

    MicroManagerProvider::CameraRef MicroManagerProvider::camera(const QString& cameraId) const
    {
        const CameraEntry entry = cameraEntry(cameraId);
        return {entry.provider, entry.camera};
    }

    MicroManagerProvider::CameraEntry MicroManagerProvider::cameraEntry(const QString& cameraId) const
    {
        QReadLocker locker(&m_camerasLock);
        return m_cameras.value(cameraId.trimmed());
    }

    QList<MicroManagerProvider::CameraEntry> MicroManagerProvider::cameras() const
    {
        QReadLocker locker(&m_camerasLock);
        return m_cameras.values();
    }

    void MicroManagerProvider::setFrameDelivery(CameraFrameDelivery* delivery)
    {
        m_delivery = delivery;
        for (const CameraEntry& entry : cameras())
        {
            if (entry.frameSource)
            {
                entry.frameSource->setFrameDelivery(delivery);
            }
        }
    }

    bool MicroManagerProvider::setFrameDeliveryMode(const QStringList& cameraIds, FrameDeliveryMode mode)
    {
        for (const QString& cameraId : cameraIds)
        {
            const CameraEntry entry = cameraEntry(cameraId);
            if (entry.local)
            {
                entry.local->setFrameDeliveryMode(mode);
                entry.lastFrameIndex->store(0);
            }
            else if (entry.frameSource && !entry.frameSource->setFrameDeliveryMode({cameraId}, mode))
            {
                return false;
            }
        }
        return true;
    }

    void MicroManagerProvider::setFrameDeliveryPaused(const QStringList& cameraIds, bool paused)
    {
        for (const QString& cameraId : cameraIds)
        {
            const CameraEntry entry = cameraEntry(cameraId);
            if (entry.local)
            {
                entry.local->setFrameDeliveryPaused(paused);
            }
            else if (entry.frameSource)
            {
                entry.frameSource->setFrameDeliveryPaused({cameraId}, paused);
            }
        }
    }

    // The frames go to the CameraFrameDelivery instead
    void MicroManagerProvider::setFrameSink(FrameSink)
    {
    }

    void MicroManagerProvider::setPreviewStateSink(PreviewStateSink sink)
    {
        m_previewStateSink = std::move(sink);
        for (const CameraEntry& entry : cameras())
        {
            entry.camera->setPreviewStateSink(m_previewStateSink);
        }
    }

    // The cameras in a DriverHost get the sink when they start
    void MicroManagerProvider::setPropertySink(PropertySink sink)
    {
        m_core->registerCallback(nullptr);
        m_propertySink = std::move(sink);
        if (!m_propertySink)
        {
            return;
        }
        m_propertyCallback = std::make_unique<PropertyCallback>(
            [this](const QString& deviceId, const QString& name, const QString& value)
            {
                m_propertySink(deviceId, scopeOneProperty(deviceId, name), value);
            });
        m_core->registerCallback(m_propertyCallback.get());
    }

    bool MicroManagerProvider::startPreview(const QString& cameraId)
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->startPreview(cameraId.trimmed());
    }

    bool MicroManagerProvider::stopPreview(const QString& cameraId)
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->stopPreview(cameraId.trimmed());
    }

    bool MicroManagerProvider::isPreviewRunning(const QString& cameraId) const
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->isPreviewRunning(cameraId.trimmed());
    }

    bool MicroManagerProvider::getExposure(const QString& cameraId, double& exposureMs) const
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->getExposure(cameraId.trimmed(), exposureMs);
    }

    bool MicroManagerProvider::setExposure(const QString& cameraId, double exposureMs)
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->setExposure(cameraId.trimmed(), exposureMs);
    }

    QStringList MicroManagerProvider::listProperties(const QString& cameraId)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->listProperties(cameraId.trimmed());
        }
        QStringList names = orElse(QStringList{}, [&]
        {
            return toQStringList(m_core->getDevicePropertyNames(name8(cameraId).c_str()));
        });
        for (QString& name : names)
        {
            name = scopeOneProperty(cameraId, name);
        }
        return names;
    }

    QString MicroManagerProvider::getProperty(const QString& cameraId,
                                              const QString& name,
                                              bool fromCache)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->getProperty(cameraId.trimmed(), name, fromCache);
        }
        return orElse(QString{}, [&]
        {
            const std::string device = name8(cameraId);
            const std::string property = name8(mmProperty(cameraId, name));
            return QString::fromStdString(
                fromCache
                    ? m_core->getPropertyFromCache(device.c_str(), property.c_str())
                    : m_core->getProperty(device.c_str(), property.c_str()));
        });
    }

    bool MicroManagerProvider::setProperty(const QString& cameraId,
                                           const QString& name,
                                           const QString& value,
                                           QString* errorMessage)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            const bool ok = provider.owner->setProperty(cameraId.trimmed(), name, value, errorMessage);
            if (ok && name.trimmed() == QLatin1String(MM::g_Keyword_Binning))
            {
                readBinning(cameraId.trimmed());
            }
            return ok;
        }
        const QString property = mmProperty(cameraId, name);
        if (property.isEmpty())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Unknown property %1").arg(name);
            return false;
        }
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(cameraId);
            m_core->setProperty(device.c_str(), name8(property).c_str(), value.toStdString().c_str());
            m_core->waitForDevice(device.c_str());
            m_core->updateSystemStateCache();
        });
    }

    QString MicroManagerProvider::getPropertyType(const QString& cameraId, const QString& name)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->getPropertyType(cameraId.trimmed(), name);
        }
        return micromanager::propertyType(*m_core, cameraId, mmProperty(cameraId, name));
    }

    bool MicroManagerProvider::isPropertyReadOnly(const QString& cameraId, const QString& name)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->isPropertyReadOnly(cameraId.trimmed(), name);
        }
        return orElse(true, [&]
        {
            return m_core->isPropertyReadOnly(name8(cameraId).c_str(), name8(mmProperty(cameraId, name)).c_str());
        });
    }

    bool MicroManagerProvider::isPropertyPreInit(const QString& cameraId, const QString& name)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->isPropertyPreInit(cameraId.trimmed(), name);
        }
        return orElse(false, [&]
        {
            return m_core->isPropertyPreInit(name8(cameraId).c_str(), name8(mmProperty(cameraId, name)).c_str());
        });
    }

    QStringList MicroManagerProvider::getAllowedPropertyValues(const QString& cameraId,
                                                               const QString& name)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->getAllowedPropertyValues(cameraId.trimmed(), name);
        }
        return orElse(QStringList{}, [&]
        {
            return toQStringList(
                m_core->getAllowedPropertyValues(name8(cameraId).c_str(), name8(mmProperty(cameraId, name)).c_str()));
        });
    }

    bool MicroManagerProvider::hasPropertyLimits(const QString& cameraId, const QString& name)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->hasPropertyLimits(cameraId.trimmed(), name);
        }
        return orElse(false, [&]
        {
            return m_core->hasPropertyLimits(name8(cameraId).c_str(), name8(mmProperty(cameraId, name)).c_str());
        });
    }

    double MicroManagerProvider::getPropertyLowerLimit(const QString& cameraId, const QString& name)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->getPropertyLowerLimit(cameraId.trimmed(), name);
        }
        return orElse(0.0, [&]
        {
            return m_core->getPropertyLowerLimit(name8(cameraId).c_str(), name8(mmProperty(cameraId, name)).c_str());
        });
    }

    double MicroManagerProvider::getPropertyUpperLimit(const QString& cameraId, const QString& name)
    {
        if (const CameraRef provider = camera(cameraId))
        {
            return provider.owner->getPropertyUpperLimit(cameraId.trimmed(), name);
        }
        return orElse(0.0, [&]
        {
            return m_core->getPropertyUpperLimit(name8(cameraId).c_str(), name8(mmProperty(cameraId, name)).c_str());
        });
    }

    bool MicroManagerProvider::setROI(const QString& cameraId,
                                      int x,
                                      int y,
                                      int width,
                                      int height)
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->setROI(cameraId.trimmed(), x, y, width, height);
    }

    bool MicroManagerProvider::clearROI(const QString& cameraId)
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->clearROI(cameraId.trimmed());
    }

    bool MicroManagerProvider::getROI(const QString& cameraId,
                                      int& x,
                                      int& y,
                                      int& width,
                                      int& height)
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->getROI(cameraId.trimmed(), x, y, width, height);
    }

    bool MicroManagerProvider::snap(const QString& cameraId,
                                    scopeone::core::ImageFrame& frame,
                                    int timeoutMs)
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->snap(cameraId.trimmed(), frame, timeoutMs);
    }

    bool MicroManagerProvider::supportsSequence(const QString& cameraId) const
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->supportsSequence(cameraId.trimmed());
    }

    bool MicroManagerProvider::snapSequence(const QString& cameraId,
                                            int count,
                                            std::vector<scopeone::core::ImageFrame>& frames,
                                            int timeoutMs,
                                            const std::function<bool()>& canceled)
    {
        const CameraRef provider = camera(cameraId);
        return provider && provider->snapSequence(cameraId.trimmed(), count, frames, timeoutMs, canceled);
    }

    bool MicroManagerProvider::getXYPosition(const QString& deviceId,
                                             double& x,
                                             double& y,
                                             QString* errorMessage) const
    {
        x = 0.0;
        y = 0.0;
        return succeeds(errorMessage, [&] { m_core->getXYPosition(name8(deviceId).c_str(), x, y); });
    }

    bool MicroManagerProvider::getZPosition(const QString& deviceId,
                                            double& z,
                                            QString* errorMessage) const
    {
        z = 0.0;
        return succeeds(errorMessage, [&] { z = m_core->getPosition(name8(deviceId).c_str()); });
    }

    bool MicroManagerProvider::setRelativeXYPosition(const QString& deviceId,
                                                     double dx,
                                                     double dy,
                                                     QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            m_core->setRelativeXYPosition(device.c_str(), dx, dy);
            m_core->waitForDevice(device.c_str());
        });
    }

    bool MicroManagerProvider::setRelativeZPosition(const QString& deviceId,
                                                    double dz,
                                                    QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            m_core->setRelativePosition(device.c_str(), dz);
            m_core->waitForDevice(device.c_str());
        });
    }

    bool MicroManagerProvider::setXYPosition(const QString& deviceId,
                                             double x,
                                             double y,
                                             QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            m_core->setXYPosition(device.c_str(), x, y);
            m_core->waitForDevice(device.c_str());
        });
    }

    bool MicroManagerProvider::setZPosition(const QString& deviceId,
                                            double z,
                                            QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            m_core->setPosition(device.c_str(), z);
            m_core->waitForDevice(device.c_str());
        });
    }

    bool MicroManagerProvider::isShutterOpen(const QString& deviceId,
                                             bool& open,
                                             QString* errorMessage) const
    {
        open = false;
        return succeeds(errorMessage, [&] { open = m_core->getShutterOpen(name8(deviceId).c_str()); });
    }

    bool MicroManagerProvider::setShutterOpen(const QString& deviceId,
                                              bool open,
                                              QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            m_core->setShutterOpen(device.c_str(), open);
            m_core->waitForDevice(device.c_str());
            m_core->updateSystemStateCache();
        });
    }

    bool MicroManagerProvider::getState(const QString& deviceId,
                                        long& state,
                                        QString* errorMessage) const
    {
        state = 0;
        return succeeds(errorMessage, [&] { state = m_core->getState(name8(deviceId).c_str()); });
    }

    bool MicroManagerProvider::setState(const QString& deviceId,
                                        long state,
                                        QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            m_core->setState(device.c_str(), state);
            m_core->waitForDevice(device.c_str());
            m_core->updateSystemStateCache();
        });
    }

    QString MicroManagerProvider::stateLabel(const QString& deviceId, long state) const
    {
        if (state < 0)
        {
            return {};
        }
        return orElse(QString{}, [&]
        {
            const std::vector<std::string> labels = m_core->getStateLabels(name8(deviceId).c_str());
            const size_t index = static_cast<size_t>(state);
            return index < labels.size() ? QString::fromStdString(labels[index]) : QString{};
        });
    }

    QStringList MicroManagerProvider::availableConfigGroups() const
    {
        return orElse(QStringList{}, [&] { return toQStringList(m_core->getAvailableConfigGroups()); });
    }

    QStringList MicroManagerProvider::availableConfigs(const QString& groupName) const
    {
        return orElse(QStringList{}, [&]
        {
            return toQStringList(m_core->getAvailableConfigs(name8(groupName).c_str()));
        });
    }

    bool MicroManagerProvider::isRole(const scopeone::core::ConfigSetting& setting) const
    {
        return setting.device == QLatin1String(MM::g_Keyword_CoreDevice);
    }

    QString MicroManagerProvider::configRole(const QString& groupName, const QString& configName,
                                             const QString& role) const
    {
        for (const scopeone::core::ConfigSetting& setting : configSettings(groupName, configName))
        {
            if (isRole(setting) && setting.property == role) return setting.value;
        }
        return {};
    }

    std::vector<scopeone::core::ConfigSetting> MicroManagerProvider::configSettings(
        const QString& groupName, const QString& configName) const
    {
        std::vector<scopeone::core::ConfigSetting> settings = orElse(std::vector<scopeone::core::ConfigSetting>{}, [&]
        {
            std::vector<scopeone::core::ConfigSetting> settings;
            const Configuration preset = m_core->getConfigData(name8(groupName).c_str(),
                                                               name8(configName).c_str());
            for (size_t index = 0; index < preset.size(); ++index)
            {
                const PropertySetting setting = preset.getSetting(index);
                const QString device = QString::fromStdString(setting.getDeviceLabel());
                settings.push_back({device,
                                    scopeOneProperty(device, QString::fromStdString(setting.getPropertyName())),
                                    QString::fromStdString(setting.getPropertyValue())});
            }
            return settings;
        });
        if (groupName.trimmed() == QLatin1String(MM::g_CFGGroup_System)
            && configName == QLatin1String(MM::g_CFGGroup_System_Startup))
        {
            QReadLocker locker(&m_camerasLock);
            settings.insert(settings.end(), m_scopeOneStartupRoles.cbegin(), m_scopeOneStartupRoles.cend());
        }
        return settings;
    }

    QString MicroManagerProvider::currentConfig(const QString& groupName) const
    {
        return orElse(QString{}, [&]() -> QString
        {
            const std::string group = name8(groupName);
            const std::vector<std::string> configs = m_core->getAvailableConfigs(group.c_str());
            QHash<QString, QString> currentValues;
            QSet<QString> failedProperties;
            for (const std::string& config : configs)
            {
                const Configuration preset = m_core->getConfigData(group.c_str(), config.c_str());
                bool matches = true;
                for (size_t index = 0; index < preset.size(); ++index)
                {
                    const PropertySetting setting = preset.getSetting(index);
                    const QString device = QString::fromStdString(setting.getDeviceLabel());
                    const QString property = scopeOneProperty(device, QString::fromStdString(setting.getPropertyName()));
                    const QString key = device + QChar(0x1f) + property;
                    if (!currentValues.contains(key) && !failedProperties.contains(key))
                    {
                        const QString value = const_cast<MicroManagerProvider*>(this)->getProperty(
                            device, property, false);
                        if (value.isNull())
                        {
                            failedProperties.insert(key);
                        }
                        else
                        {
                            currentValues.insert(key, value);
                        }
                    }
                    if (failedProperties.contains(key)
                        || currentValues.value(key)
                               != QString::fromStdString(setting.getPropertyValue()))
                    {
                        matches = false;
                        break;
                    }
                }
                if (matches)
                {
                    return QString::fromStdString(config);
                }
            }
            return {};
        });
    }

    bool MicroManagerProvider::setConfig(const QString& groupName,
                                         const QString& configName,
                                         QString* errorMessage)
    {
        QString failure;
        const bool ok = succeeds(errorMessage, [&]
        {
            const Configuration preset = m_core->getConfigData(name8(groupName).c_str(),
                                                               name8(configName).c_str());
            std::vector<PropertySetting> pending;
            pending.reserve(preset.size());
            for (size_t index = 0; index < preset.size(); ++index)
            {
                pending.push_back(preset.getSetting(index));
            }

            // A setting can depend on another one in the same preset, so retry until a pass makes no progress
            while (!pending.empty())
            {
                std::vector<PropertySetting> failed;
                QString failureDescription;
                for (const PropertySetting& setting : pending)
                {
                    const QString device = QString::fromStdString(setting.getDeviceLabel());
                    const QString property = scopeOneProperty(device, QString::fromStdString(setting.getPropertyName()));
                    const QString value = QString::fromStdString(setting.getPropertyValue());
                    QString error;
                    if (!setProperty(device, property, value, &error))
                    {
                        failed.push_back(setting);
                        failureDescription = QStringLiteral("%1.%2 = %3: %4")
                                                 .arg(device, property, value, error);
                    }
                }
                if (failed.size() == pending.size())
                {
                    failure = QStringLiteral("Failed to apply config preset %1 = %2 at %3")
                                  .arg(groupName, configName, failureDescription);
                    return;
                }
                pending = std::move(failed);
            }

            m_core->waitForSystem();
            m_core->updateSystemStateCache();
        });
        if (ok && !failure.isEmpty())
        {
            if (errorMessage)
            {
                *errorMessage = failure;
            }
            return false;
        }
        return ok;
    }

    bool MicroManagerProvider::defineConfigGroup(const QString& groupName, QString* errorMessage)
    {
        return succeeds(errorMessage, [&] { m_core->defineConfigGroup(name8(groupName).c_str()); });
    }

    bool MicroManagerProvider::deleteConfigGroup(const QString& groupName, QString* errorMessage)
    {
        if (groupName.trimmed() == QLatin1String(MM::g_CFGGroup_System))
        {
            QWriteLocker locker(&m_camerasLock);
            m_scopeOneStartupRoles.clear();
        }
        return succeeds(errorMessage, [&] { m_core->deleteConfigGroup(name8(groupName).c_str()); });
    }

    bool MicroManagerProvider::renameConfigGroup(const QString& groupName, const QString& newGroup,
                                                 QString* errorMessage)
    {
        return succeeds(errorMessage, [&] { m_core->renameConfigGroup(name8(groupName).c_str(), name8(newGroup).c_str()); });
    }

    bool MicroManagerProvider::defineConfig(const QString& groupName, const QString& configName,
                                            const std::vector<scopeone::core::ConfigSetting>& settings,
                                            QString* errorMessage)
    {
        // Position of a Z stage became an empty property name in MMCore, a preset that failed only
        // when it was set, so it is refused here as in setProperty
        for (const auto& setting : settings)
        {
            if (mmProperty(setting.device, setting.property).isEmpty())
            {
                if (errorMessage) *errorMessage = QStringLiteral("Unknown property %1").arg(setting.property);
                return false;
            }
        }
        std::vector<ConfigSetting> mmSettings;
        std::vector<ConfigSetting> scopeOneRoles;
        for (const auto& setting : settings)
        {
            (isScopeOneRole(groupName.trimmed(), configName, setting) ? scopeOneRoles : mmSettings).push_back(setting);
        }
        if (groupName.trimmed() == QLatin1String(MM::g_CFGGroup_System)
            && configName == QLatin1String(MM::g_CFGGroup_System_Startup))
        {
            QWriteLocker locker(&m_camerasLock);
            m_scopeOneStartupRoles = scopeOneRoles;
        }
        // The preset is defined in MMCore even when it holds ScopeOne roles only, so it stays listed
        return succeeds(errorMessage, [&]
        {
            const std::string group = name8(groupName), config = name8(configName);
            if (!m_core->isGroupDefined(group.c_str())) m_core->defineConfigGroup(group.c_str());
            m_core->defineConfig(group.c_str(), config.c_str());
            for (const auto& setting : mmSettings)
                m_core->defineConfig(group.c_str(), config.c_str(), name8(setting.device).c_str(),
                                     name8(mmProperty(setting.device, setting.property)).c_str(),
                                     name8(setting.value).c_str());
        });
    }

    bool MicroManagerProvider::deleteConfig(const QString& groupName, const QString& configName,
                                            QString* errorMessage)
    {
        if (groupName.trimmed() == QLatin1String(MM::g_CFGGroup_System)
            && configName.trimmed() == QLatin1String(MM::g_CFGGroup_System_Startup))
        {
            QWriteLocker locker(&m_camerasLock);
            m_scopeOneStartupRoles.clear();
        }
        return succeeds(errorMessage, [&] { m_core->deleteConfig(name8(groupName).c_str(), name8(configName).c_str()); });
    }

    bool MicroManagerProvider::renameConfig(const QString& groupName, const QString& configName,
                                            const QString& newName, QString* errorMessage)
    {
        return succeeds(errorMessage, [&] { m_core->renameConfig(name8(groupName).c_str(), name8(configName).c_str(), name8(newName).c_str()); });
    }

    // The core focuses with the autofocus device it currently uses
    bool MicroManagerProvider::runAutofocus(const QString& deviceId, QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            if (m_core->getAutoFocusDevice() != device)
            {
                m_core->setAutoFocusDevice(device.c_str());
            }
            m_core->fullFocus();
            // As pymmcore-plus, the focus is read once the devices that the autofocus moved settled
            m_core->waitForSystem();
        });
    }

    bool MicroManagerProvider::isContinuousFocusEnabled(const QString& deviceId) const
    {
        return orElse(false, [&] { return autofocusIs(deviceId) && m_core->isContinuousFocusEnabled(); });
    }

    bool MicroManagerProvider::isContinuousFocusLocked(const QString& deviceId) const
    {
        return orElse(false, [&] { return autofocusIs(deviceId) && m_core->isContinuousFocusLocked(); });
    }

    bool MicroManagerProvider::enableContinuousFocus(const QString& deviceId, bool enable, QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            if (m_core->getAutoFocusDevice() != device)
            {
                m_core->setAutoFocusDevice(device.c_str());
            }
            m_core->enableContinuousFocus(enable);
        });
    }

    // The core reports the continuous focus of the autofocus device it uses
    bool MicroManagerProvider::autofocusIs(const QString& deviceId) const
    {
        return m_core->getAutoFocusDevice() == name8(deviceId);
    }

    long MicroManagerProvider::stageSequenceCapacity(const QString& deviceId) const
    {
        return orElse(0L, [&]
        {
            const std::string device = name8(deviceId);
            return m_core->isStageSequenceable(device.c_str()) ? m_core->getStageSequenceMaxLength(device.c_str()) : 0;
        });
    }

    bool MicroManagerProvider::startStageSequence(const QString& deviceId,
                                                  const std::vector<double>& positions,
                                                  QString* errorMessage)
    {
        return succeeds(errorMessage, [&]
        {
            const std::string device = name8(deviceId);
            m_core->loadStageSequence(device.c_str(), positions);
            m_core->startStageSequence(device.c_str());
        });
    }

    void MicroManagerProvider::stopStageSequence(const QString& deviceId)
    {
        succeeds(nullptr, [&] { m_core->stopStageSequence(name8(deviceId).c_str()); });
    }

    long MicroManagerProvider::propertySequenceCapacity(const QString& deviceId, const QString& name)
    {
        if (const CameraRef provider = camera(deviceId))
        {
            return provider.owner->propertySequenceCapacity(deviceId.trimmed(), name);
        }
        return micromanager::propertySequenceCapacity(*m_core, deviceId, mmProperty(deviceId, name));
    }

    bool MicroManagerProvider::startPropertySequence(const QString& deviceId,
                                                     const QString& name,
                                                     const QStringList& values,
                                                     QString* errorMessage)
    {
        if (const CameraRef provider = camera(deviceId))
        {
            return provider.owner->startPropertySequence(deviceId.trimmed(), name, values, errorMessage);
        }
        return micromanager::startPropertySequence(*m_core, deviceId, mmProperty(deviceId, name), values, errorMessage);
    }

    void MicroManagerProvider::stopPropertySequence(const QString& deviceId, const QString& name)
    {
        if (const CameraRef provider = camera(deviceId))
        {
            provider.owner->stopPropertySequence(deviceId.trimmed(), name);
            return;
        }
        micromanager::stopPropertySequence(*m_core, deviceId, mmProperty(deviceId, name));
    }

    int MicroManagerProvider::binning(const QString& cameraId) const
    {
        QReadLocker locker(&m_camerasLock);
        return m_binnings.value(cameraId.trimmed(), 1);
    }

    double MicroManagerProvider::magnification() const
    {
        return orElse(1.0, [&] { return m_core->getMagnificationFactor(); });
    }

    void MicroManagerProvider::readBinning(const QString& cameraId)
    {
        const CameraRef provider = camera(cameraId);
        // Cameras name their binning "2" or "2x2"
        const QString value = provider.owner->getProperty(cameraId, QLatin1String(MM::g_Keyword_Binning), false);
        const int binning = (std::max)(1, value.section(QLatin1Char('x'), 0, 0).toInt());
        QWriteLocker locker(&m_camerasLock);
        m_binnings.insert(cameraId, binning);
    }
}
