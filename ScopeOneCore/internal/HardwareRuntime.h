#pragma once

#include <QObject>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QMutex>
#include <QReadWriteLock>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "scopeone/Device.h"
#include "scopeone/HardwareCapabilities.h"
#include "scopeone/Camera.h"
#include "scopeone/CameraSettings.h"
#include "scopeone/ExperimentDocument.h"
#include "scopeone/HardwareConfiguration.h"
#include "internal/CameraFrameDelivery.h"
#include "internal/ScopeOneProvider.h"

namespace scopeone::core::internal
{
    class DaqDeviceManager;
    class MicroManagerProvider;
    class SignalSourceManager;

    // The devices that loading a cfg file gave, over every provider
    struct ConfigurationLoadResult
    {
        QStringList cameraIds;
        QStringList failedDevices;
        // The cameras that did not start, which fail the load
        QStringList failedCameras;
        int successCount{0};
        int failCount{0};
        int skippedCameraCount{0};
        bool foundCamera{false};
        QList<HardwareDeviceDescriptor> devices;
    };

    // The values that one device property takes on successive triggers of the camera
    struct PropertySequence
    {
        QString device;
        QString property;
        std::vector<QString> values;
    };

    class DeviceRegistry : public QObject
    {
        Q_OBJECT

    public:
        explicit DeviceRegistry(QObject* parent = nullptr);

        void clear();
        bool registerProvider(const DevicePtr& provider,
                              const HardwareProviderDescriptor& descriptor,
                              const QList<HardwareDeviceDescriptor>& devices);
        void unregisterProvider(const QString& providerId);
        QList<HardwareProviderDescriptor> providers() const;
        QList<HardwareDeviceDescriptor> devices() const;
        HardwareDeviceDescriptor device(const QString& logicalId) const;
        DevicePtr provider(const QString& providerId) const;
        DevicePtr providerForDevice(const QString& logicalId) const;

    signals:
        void changed();

    private:
        struct ProviderEntry
        {
            DevicePtr provider;
            HardwareProviderDescriptor descriptor;
            QList<HardwareDeviceDescriptor> devices;
        };

        mutable QReadWriteLock m_lock;
        QHash<QString, ProviderEntry> m_providers;
    };

    // The hardware of every provider, for the parts of ScopeOne above the providers, which reach
    // the hardware only through it. It routes each call to the provider of the device, and the
    // calls that span providers, such as "All" cameras or the default stages, it answers itself.
    // Every provider reaches it through the same interfaces, those of the driver SDK.
    class HardwareRuntime : public QObject
    {
        Q_OBJECT

    public:
        explicit HardwareRuntime(QObject* parent = nullptr);

        // A run of Core itself, an experiment, an operation or a mosaic, and the halts before it began. A
        // command that waits for another thread is a run without a name.
        struct Run
        {
            QString name;
            quint64 halts{0};
        };
        // Makes the device writes of this thread belong to a run. Core logs the requests of clients and
        // of the window, while the moves and settings of its own runs went to no log, so each write made
        // inside a named run is passed to the action logger with the run. A halt ends every run that
        // began before it: from then on the runtime refuses its moves, settings and exposures.
        class RunContext
        {
        public:
            explicit RunContext(const Run& run);
            ~RunContext();
            RunContext(const RunContext&) = delete;
            RunContext& operator=(const RunContext&) = delete;

        private:
            std::optional<Run> m_previous;
        };
        Run newRun(const QString& name) const { return {name, m_halts.load()}; }
        // The run of this thread, or a new one without a name outside a run
        Run currentRun() const;
        // Whether a halt has ended the run of this thread
        bool runHalted() const;
        bool halted(const Run& run) const { return run.halts != m_halts.load(); }
        // Ends the runs and keeps what lightsOff switches off
        void halt();
        // Switches the light sources off and closes the shutter that lights the sample
        void lightsOff();
        using ActionLogger = std::function<void(const QString& operation, const QJsonObject& parameters,
                                                bool success, const QString& error)>;
        void setActionLogger(ActionLogger logger) { m_actionLogger = std::move(logger); }
        QString configurationPath() const { return m_configurationPath; }

        // One camera, or all cameras for "All"
        bool startPreview(const QString& cameraIdOrAll);
        bool stopPreview(const QString& cameraIdOrAll);
        bool isPreviewRunning(const QString& cameraId) const;
        bool getExposure(const QString& cameraIdOrAll, double& exposureMs) const;
        bool setExposure(const QString& cameraIdOrAll, double exposureMs, QString* errorMessage = nullptr);
        QStringList listProperties(const QString& cameraId);
        QString getProperty(const QString& cameraId,
                            const QString& name,
                            bool fromCache = false);
        bool setProperty(const QString& cameraId,
                         const QString& name,
                         const QString& value,
                         QString* errorMessage = nullptr);
        QString getPropertyType(const QString& cameraId, const QString& name);
        bool isPropertyReadOnly(const QString& cameraId, const QString& name);
        bool isPropertyPreInit(const QString& cameraId, const QString& name);
        QStringList getAllowedPropertyValues(const QString& cameraId,
                                             const QString& name);
        bool hasPropertyLimits(const QString& cameraId, const QString& name);
        double getPropertyLowerLimit(const QString& cameraId, const QString& name);
        double getPropertyUpperLimit(const QString& cameraId, const QString& name);
        bool setROI(const QString& cameraId, int x, int y, int width, int height);
        bool clearROI(const QString& cameraId);
        bool getROI(const QString& cameraId,
                    int& x,
                    int& y,
                    int& width,
                    int& height);
        // Takes one image with every camera at once, with the shutter open around all of them. The
        // frames of the cameras that succeeded are given also when another failed.
        // The exposures are those the cameras had, whoever set them.
        bool snap(const QStringList& cameraIds,
                  QMap<QString, ImageFrame>& frames,
                  QHash<QString, double>& exposuresMs,
                  QString* errorMessage = nullptr);
        bool supportsSequence(const QString& cameraId) const;
        bool snapSequence(const QString& cameraId,
                          int count,
                          std::vector<ImageFrame>& frames,
                          QHash<QString, double>& exposuresMs,
                          const std::function<bool()>& canceled);
        void setFrameDeliveryPaused(const QStringList& cameraIds, bool paused);
        // Enabling hands over the last preTriggerCount frames of each camera's pre-trigger buffer
        bool setRecordingFrameDeliveryEnabled(const QStringList& cameraIds,
                                              bool enabled,
                                              QList<ImageFrame>* preTriggerFrames = nullptr,
                                              int preTriggerCount = 0);
        // Keeps the last frames of the cameras for record triggers with frames before the threshold
        bool setPreTriggerFrames(const QHash<QString, int>& frameCounts, const QHash<QString, qint64>& byteLimits);
        bool setHighRateFrameDeliveryEnabled(const QStringList& cameraIds,
                                             bool enabled);
        // Sets the preview interval of this process and sends the delivery modes again, which
        // carry it to DriverHost
        bool setPreviewFrameInterval(int intervalMs);
        bool isProcessingFrameTokenCurrent(const QString& cameraId, quint64 token);
        void finishProcessingFrame(const QString& cameraId, quint64 token);
        QString defaultXYStage() const;
        QString defaultZStage() const;
        bool getXYPosition(const QString& deviceId,
                           double& x,
                           double& y,
                           QString* errorMessage = nullptr) const;
        bool getZPosition(const QString& deviceId,
                          double& z,
                          QString* errorMessage = nullptr) const;
        bool setRelativeXYPosition(const QString& deviceId,
                                   double dx,
                                   double dy,
                                   QString* errorMessage = nullptr);
        bool setRelativeZPosition(const QString& deviceId,
                                  double dz,
                                  QString* errorMessage = nullptr);
        bool setXYPosition(const QString& deviceId,
                           double x,
                           double y,
                           QString* errorMessage = nullptr);
        bool setZPosition(const QString& deviceId,
                          double z,
                          QString* errorMessage = nullptr);
        bool isShutterOpen(const QString& deviceId,
                           bool& open,
                           QString* errorMessage = nullptr) const;
        bool setShutterOpen(const QString& deviceId,
                            bool open,
                            QString* errorMessage = nullptr);
        bool getState(const QString& deviceId,
                      long& state,
                      QString* errorMessage = nullptr) const;
        bool setState(const QString& deviceId,
                      long state,
                      QString* errorMessage = nullptr);
        QString stateLabel(const QString& deviceId, long state) const;
        std::vector<LightSourceLine> lightSources() const;
        bool setLightSource(const LightSourceLine& source, QString* errorMessage);
        bool reloadRoles(QString* errorMessage);
        QStringList availableConfigGroups() const;
        QStringList availableConfigs(const QString& groupName) const;
        QString currentConfig(const QString& groupName) const;
        // The same from the property cache, without reading a device
        QString cachedConfig(const QString& groupName);
        std::vector<scopeone::core::ConfigSetting> configSettings(
            const QString& groupName, const QString& configName) const;
        // The shutter that the preset selects, empty when it leaves the shutter as it is
        QString configShutter(const QString& groupName, const QString& configName) const;
        // The settings of the preset that are device properties, without the roles it assigns
        std::vector<scopeone::core::ConfigSetting> configProperties(
            const QString& groupName, const QString& configName) const;
        // The presets of every provider, merged by name
        bool setConfig(const QString& groupName,
                       const QString& configName,
                       QString* errorMessage = nullptr);
        // A new group with one preset Default of the properties, in one edit of the cfg
        bool createConfigGroup(const QString& group, const QList<ConfigSetting>& properties,
                               QString* errorMessage = nullptr);
        bool removeConfigGroup(const QString& group, QString* errorMessage = nullptr);
        bool renameConfigGroup(const QString& group, const QString& newGroup, QString* errorMessage = nullptr);
        bool setConfigPreset(const QString& group, const QString& preset,
                             const std::vector<scopeone::core::ConfigSetting>& settings,
                             QString* errorMessage = nullptr);
        bool removeConfigPreset(const QString& group, const QString& preset, QString* errorMessage = nullptr);
        bool renameConfigPreset(const QString& group, const QString& preset, const QString& newPreset,
                                QString* errorMessage = nullptr);
        bool setConfigGroupProperties(const QString& group, const QList<ConfigSetting>& properties,
                                      QString* errorMessage = nullptr);
        // The startup settings of the cfg after a load, and the roles the providers hold. The
        // runtime opens and closes the shutter around the images itself.
        void applyStartupSettings();
        // The shutdown settings of the cfg, before the devices are released
        void applyShutdownSettings();

        // The configuration group whose presets are the channels, the ChannelGroup role of the cfg
        QString channelGroup() const { return m_channelGroupRole; }
        bool autoShutter() const { return m_autoShutter; }
        void setAutoShutter(bool enabled) { m_autoShutter = enabled; }
        // An MDA sequence drives the shutter from its start to its end, also between its blocks,
        // and the preview does not open or close it meanwhile
        void setShutterHeldByAcquisition(bool held);
        QString defaultShutter() const;
        // Opens or closes the shutter that lights the sample for the cameras
        bool setDefaultShutterOpen(bool open, QString* errorMessage = nullptr);
        bool hasAutofocus() const;
        bool runAutofocus(QString* errorMessage = nullptr);
        // The continuous focus of the autofocus device, such as a Perfect Focus System
        bool isContinuousFocusEnabled() const;
        bool isContinuousFocusLocked() const;
        bool enableContinuousFocus(bool enable, QString* errorMessage = nullptr);
        // The FocusDirection of the cfg for a focus device: 1 when a larger position moves the
        // objective toward the sample, -1 away from it, 0 unknown
        int focusDirection(const QString& focusDevice) const;
        long focusSequenceCapacity(const QString& focusDevice) const;
        bool startFocusSequence(const QString& focusDevice,
                                const std::vector<double>& positions,
                                QString* errorMessage = nullptr);
        void stopFocusSequence(const QString& focusDevice);
        long propertySequenceCapacity(const QString& device, const QString& property) const;
        bool startPropertySequences(const std::vector<PropertySequence>& sequences,
                                    QString* errorMessage = nullptr);
        void stopPropertySequences(const std::vector<PropertySequence>& sequences);

        // The ScopeOneLimit lines of the cfg. Every command that sets a limited property, exposure or
        // stage position is refused as a whole when a value leaves its range.
        QList<HardwareConfiguration::Limit> limits() const;
        std::optional<double> lightBudgetS() const { return m_lightBudgetS; }
        // The exposure the sample got since the cfg was loaded
        double lightExposureS() const { return m_lightExposureS.load(); }
        void setLightExposureS(double seconds) { m_lightExposureS.store(seconds); }
        std::optional<double> watchdogS() const { return m_watchdogS; }
        bool checkLimit(const QString& device, const QString& property, double value,
                        QString* errorMessage) const;
        bool checkXYLimit(const QString& device, double x, double y, QString* errorMessage) const;
        // Refuses a plan whose exposures, positions, Z positions or channel presets leave a limit,
        // before anything moves. The shift of the autofocus is checked as each move is made.
        bool checkPlanLimits(const ExperimentPlan& plan, QString* errorMessage) const;

        // Where the frames of every camera arrive
        CameraFrameDelivery* frameDelivery() { return &m_frameDelivery; }
        SignalSourceManager* signalSourceManager() const { return m_signalSourceManager; }
        DaqDeviceManager* daqDeviceManager() const { return m_daqDeviceManager; }
        // The pixel size preset of the cfg that holds for the camera: the first whose settings all
        // hold, as in Micro-Manager, where a setting of the Camera role holds for that camera only
        std::optional<HardwareConfiguration::PixelSize> pixelSizePreset(const QString& cameraId) const;
        // The pixel size and the affine of that preset scaled by the binning of the camera and the
        // magnification, as MMCore scales them
        double pixelSizeUm(const QString& cameraId) const;
        std::optional<std::array<double, 6>> pixelSizeAffine(const QString& cameraId) const;
        // Writes the pixel size, and the affine when given, into the preset that holds for the camera,
        // both measured at its current binning. Without one a preset is added that holds for the
        // camera and, with a group, for the current preset of the group. A name renames the preset, or
        // names the new one. 0 removes the preset.
        bool setPixelSize(const QString& cameraId, double pixelSizeUm,
                          const std::optional<std::array<double, 4>>& affine, const QString& group,
                          const QString& name, QString* errorMessage);
        // The camera in ScopeOne's terms, with properties its entry of the device property snapshot
        CameraSettings cameraSettings(const QString& cameraId, const QJsonObject& properties) const;

        // The folders of the device adapters besides the one of the application
        QStringList deviceAdapterSearchPaths() const;
        void setDeviceAdapterSearchPaths(const QStringList& paths);
        // Loads the devices of the cfg file and starts the cameras. It blocks, so it runs on a
        // worker thread, while the devices are registered on the thread of the runtime. A failed
        // load leaves no device loaded.
        bool loadConfiguration(const QString& configPath, ConfigurationLoadResult& result,
                               QString& errorMessage);
        // False when a device conflicts with registered hardware
        bool registerLoadedDevices();
        void setConfigurationPath(const QString& path);
        QString configuredCamera() const { return m_cameraRole; }
        // The cameras and devices that run in DriverHosts, unregistered and to be destroyed on a
        // worker thread, as their DriverHosts take time to exit
        QList<DevicePtr> takeDriverHosts();
        void stopAllPreviews();
        // Takes the devices that stay loaded until unloadDevices out of the registry
        void clearLoadedDevices();
        bool unloadDevices(QString* errorMessage = nullptr);
        QList<HardwareDeviceDescriptor> devices() const { return m_registry.devices(); }
        static QString microManagerVersion();
        void clear();
        bool registerProvider(const DevicePtr& provider);
        void unregisterProvider(const QString& providerId);
        void stopPreviewForProvider(const QString& providerId);

    signals:
        void frameReady(const ImageFrame& frame);
        void devicesChanged();
        void previewStateChanged(bool running);
        // A property has another value, by a write of ScopeOne or by the device itself. The exposure of
        // a camera comes as its property Exposure. Emitted on any thread.
        void propertyChanged(const QString& device, const QString& name, const QString& value);

    private:
        // Runs write and, inside a run, logs it with the parameters as they are after write
        template <typename Write>
        bool logged(const QString& operation, const QJsonObject& parameters, QString* errorMessage, Write write);
        ActionLogger m_actionLogger;
        // Runs write and emits propertyChanged for the settings that it changed
        template <typename Write>
        bool reported(const std::vector<ConfigSetting>& settings, Write write);
        bool setCameraExposure(const QString& cameraId, double exposureMs);
        // Refuses a write of a run that a halt has ended
        bool refusedByHalt(QString* errorMessage) const;
        // The cameras that take images now, with their exposures
        mutable QMutex m_exposingMutex;
        QHash<QString, double> m_exposing;
        // The last known value of each property, read while its camera takes images
        QHash<QString, QString> m_knownProperties;
        QHash<QString, double> beginExposing(const QStringList& cameraIds);
        void endExposing(const QStringList& cameraIds);
        std::optional<double> exposingMs(const QString& cameraIdOrAll) const;
        bool refusedWhileExposing(const QString& cameraIdOrAll, QString* errorMessage) const;
        std::atomic<quint64> m_halts{0};
        QMutex m_haltLightsMutex;
        std::vector<LightSourceLine> m_haltLights;
        std::atomic<double> m_lightExposureS{0.0};
        // Takes the roles and the limits of the cfg
        void applyRoles(const HardwareConfiguration& document);
        std::optional<HardwareConfiguration::Limit> limit(const QString& device, const QString& property) const;
        // A property value with a limit has to be a number inside it
        bool checkPropertyLimit(const QString& device, const QString& property, const QString& value,
                                QString* errorMessage) const;
        bool editConfigGroups(const QStringList& groups,
                              const std::function<bool(HardwareConfiguration&, QString*)>& edit,
                              QString* errorMessage);
        bool presetSettingsForEdit(const QList<ConfigSetting>& settings, QString* errorMessage) const;
        Camera* cameraForDevice(const QString& logicalId) const;
        // The binning of the camera over the magnification, by which a pixel size of the cfg scales
        double pixelScale(const QString& cameraId) const;
        Device* propertyDeviceForDevice(const QString& logicalId) const;
        XYStage* xyStageForDevice(const QString& logicalId) const;
        ZStage* zStageForDevice(const QString& logicalId) const;
        Shutter* shutterForDevice(const QString& logicalId) const;
        Shutter* configuredShutter(QString* deviceId) const;
        Autofocus* configuredAutofocus(QString* deviceId) const;
        QString roleDevice(const QString& role, const QString& configured, HardwareDeviceKind kind) const;
        bool anyCameraRunning() const;
        StateDevice* stateDeviceForDevice(const QString& logicalId) const;
        std::vector<ScopeOneConfigGroupLine> scopeOneConfigLines() const;
        // Sets the lines of loaded devices, stopping at the first property that cannot be set
        bool applyScopeOneLines(const QList<ScopeOneConfigGroupLine>& lines, QString* errorMessage);
        QList<QPair<CameraFrameSource*, QStringList>> frameSourcesFor(const QStringList& cameraIds) const;
        bool applyFrameDeliveryModes(const QHash<QString, FrameDeliveryMode>& modes);


        DeviceRegistry m_registry;
        std::shared_ptr<MicroManagerProvider> m_microManager;
        ScopeOneProvider m_scopeOne;
        QString m_configurationPath;
        QString m_cameraRole;
        QString m_xyStageRole;
        QString m_focusRole;
        QString m_shutterRole;
        QString m_autofocusRole;
        QString m_channelGroupRole;
        std::atomic<bool> m_autoShutter{true};
        std::atomic<bool> m_shutterHeldByAcquisition{false};
        // Whether a camera ran when the preview state was last published, on the thread of the runtime
        bool m_camerasRunning{false};
        // Read on the hardware and MDA threads, set when a cfg is loaded or edited
        mutable QReadWriteLock m_limitsLock;
        QList<HardwareConfiguration::Limit> m_limits;
        std::optional<double> m_lightBudgetS;
        std::optional<double> m_watchdogS;
        QList<HardwareConfiguration::PixelSize> m_pixelSizes;
        QHash<QString, int> m_focusDirections;
        // The limits of the last cfg loaded, kept when the path is cleared, as its shutdown
        // settings are applied after that
        QList<HardwareConfiguration::Limit> m_shutdownLimits;
        SignalSourceManager* m_signalSourceManager{nullptr};
        DaqDeviceManager* m_daqDeviceManager{nullptr};

        CameraFrameDelivery m_frameDelivery;
    };
}
