// A driver written the way a camera maker would write one. It uses only the headers of
// scopeone::DriverSDK. Where a real driver calls its vendor SDK, this one renders the test
// patterns of TestPatterns.h on an acquisition thread, as a vendor SDK delivers frames from a
// thread of its own.
#include "TestPatterns.h"
#include "scopeone/Clock.h"

#include "scopeone/DriverSDK.h"

#include <QMutex>
#include <QMutexLocker>
#include <QObject>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <memory>
#include <random>
#include <thread>
#include <utility>
#include <vector>

namespace example_camera
{
    using scopeone::core::Camera;
    using scopeone::core::Device;
    using scopeone::core::HardwareDeviceDescriptor;
    using scopeone::core::HardwareDeviceKind;
    using scopeone::core::HardwareProviderDescriptor;
    using scopeone::core::Hub;
    using scopeone::core::ImageFrame;
    using scopeone::core::ImagePixelFormat;
    using scopeone::core::XYStage;
    using scopeone::core::ZStage;

    constexpr int kBitsPerSample = 12;
    constexpr double kMinimumExposureMs = 1.0;
    constexpr double kMaximumExposureMs = 1000.0;
    constexpr double kXYSpeedUmPerMs = 1.0;

    using Clock = std::chrono::steady_clock;

    // A light that lights the whole field. It is switched on and off and set to a power, and the
    // camera adds the light it gave during each exposure.
    class Light
    {
    public:
        // On the scale of TestPatterns::render, the field level at full power
        static constexpr double kLevel = 120.0;

        Light()
        {
            m_changes.push_back({Clock::now(), 0.0});
        }

        bool isOn() const
        {
            QMutexLocker locker(&m_mutex);
            return m_on;
        }

        void setOn(bool on)
        {
            QMutexLocker locker(&m_mutex);
            m_on = on;
            changeLocked();
        }

        double powerPercent() const
        {
            QMutexLocker locker(&m_mutex);
            return m_powerPercent;
        }

        bool setPowerPercent(double percent)
        {
            if (percent < 0.0 || percent > 100.0)
            {
                return false;
            }
            QMutexLocker locker(&m_mutex);
            m_powerPercent = percent;
            changeLocked();
            return true;
        }

        // The field level integrated from start to end, in level x milliseconds
        double levelMs(Clock::time_point start, Clock::time_point end) const
        {
            QMutexLocker locker(&m_mutex);
            double sum = 0.0;
            for (std::size_t index = 0; index < m_changes.size(); ++index)
            {
                const Clock::time_point from = (std::max)(start, m_changes[index].time);
                const Clock::time_point to = index + 1 < m_changes.size()
                                                 ? (std::min)(end, m_changes[index + 1].time)
                                                 : end;
                if (to > from)
                {
                    sum += m_changes[index].level * std::chrono::duration<double, std::milli>(to - from).count();
                }
            }
            return sum;
        }

    private:
        struct Change
        {
            Clock::time_point time;
            double level;
        };

        void changeLocked()
        {
            const Clock::time_point now = Clock::now();
            m_changes.push_back({now, m_on ? kLevel * m_powerPercent / 100.0 : 0.0});
            // Keeping a number of changes dropped the level at the start of a long exposure when
            // the power was changed often, so changes go by age: the one in force at the start of
            // any exposure, which lasts at most kMaximumExposureMs, is kept
            const Clock::time_point oldest = now - std::chrono::milliseconds(2 * static_cast<int>(kMaximumExposureMs));
            while (m_changes.size() > 1 && m_changes[1].time <= oldest)
            {
                m_changes.pop_front();
            }
        }

        mutable QMutex m_mutex;
        bool m_on{false};
        double m_powerPercent{100.0};
        // The level from each change on, oldest first
        std::deque<Change> m_changes;
    };

    // One camera. It stands in for the handle a vendor SDK gives out for a camera.
    class ExampleCamera
    {
    public:
        // zUm, xUm and yUm are the positions of the Z stage and the XY stage the camera looks
        // through and light the light on its field, or null for a camera without them
        ExampleCamera(QString id, std::shared_ptr<const TestPatterns> patterns, int sensorWidth, int sensorHeight,
                      const std::atomic<double>* zUm, const std::atomic<double>* xUm,
                      const std::atomic<double>* yUm, const Light* light)
            : m_id(std::move(id))
              , m_patterns(std::move(patterns))
              , m_zUm(zUm)
              , m_xUm(xUm)
              , m_yUm(yUm)
              , m_light(light)
              , m_sensorWidth(sensorWidth)
              , m_sensorHeight(sensorHeight)
              , m_roiWidth(sensorWidth)
              , m_roiHeight(sensorHeight)
        {
        }

        ~ExampleCamera()
        {
            stop();
        }

        const QString& id() const { return m_id; }

        void setFrameSink(Camera::FrameSink sink)
        {
            QMutexLocker locker(&m_mutex);
            m_sink = std::move(sink);
        }

        bool start()
        {
            if (m_running.exchange(true))
            {
                return true;
            }
            m_thread = std::thread([this]()
            {
                while (m_running.load())
                {
                    const ImageFrame frame = expose();
                    Camera::FrameSink sink;
                    {
                        QMutexLocker locker(&m_mutex);
                        sink = m_sink;
                    }
                    if (sink && m_running.load())
                    {
                        sink(frame);
                    }
                }
            });
            return true;
        }

        bool stop()
        {
            m_running.store(false);
            if (m_thread.joinable())
            {
                m_thread.join();
            }
            return true;
        }

        bool isRunning() const { return m_running.load(); }

        double exposureMs() const
        {
            QMutexLocker locker(&m_mutex);
            return m_exposureMs;
        }

        bool setExposureMs(double exposureMs)
        {
            if (exposureMs < kMinimumExposureMs || exposureMs > kMaximumExposureMs)
            {
                return false;
            }
            QMutexLocker locker(&m_mutex);
            m_exposureMs = exposureMs;
            return true;
        }

        // The region of interest is in binned pixels, as in Micro-Manager
        bool setRoi(int x, int y, int width, int height)
        {
            QMutexLocker locker(&m_mutex);
            if (x < 0 || y < 0 || width <= 0 || height <= 0
                || x + width > m_sensorWidth / m_binning || y + height > m_sensorHeight / m_binning)
            {
                return false;
            }
            m_roiX = x;
            m_roiY = y;
            m_roiWidth = width;
            m_roiHeight = height;
            return true;
        }

        void roi(int& x, int& y, int& width, int& height) const
        {
            QMutexLocker locker(&m_mutex);
            x = m_roiX;
            y = m_roiY;
            width = m_roiWidth;
            height = m_roiHeight;
        }

        bool clearRoi()
        {
            QMutexLocker locker(&m_mutex);
            clearRoiLocked();
            return true;
        }

        int binning() const
        {
            QMutexLocker locker(&m_mutex);
            return m_binning;
        }

        // A new binning resets the region of interest to the whole sensor
        bool setBinning(int binning)
        {
            if (binning != 1 && binning != 2 && binning != 4)
            {
                return false;
            }
            QMutexLocker locker(&m_mutex);
            m_binning = binning;
            clearRoiLocked();
            return true;
        }

        int gain() const
        {
            QMutexLocker locker(&m_mutex);
            return m_gain;
        }

        bool setGain(int gain)
        {
            if (gain < 1 || gain > 16)
            {
                return false;
            }
            QMutexLocker locker(&m_mutex);
            m_gain = gain;
            return true;
        }

        TestPattern pattern() const
        {
            QMutexLocker locker(&m_mutex);
            return m_pattern;
        }

        void setPattern(TestPattern pattern)
        {
            QMutexLocker locker(&m_mutex);
            m_pattern = pattern;
        }

        // Waits one exposure and reads out the region of interest
        ImageFrame expose()
        {
            double exposureMs = 0.0;
            int roiX = 0;
            int roiY = 0;
            int roiWidth = 0;
            int roiHeight = 0;
            int gain = 1;
            int binning = 1;
            TestPattern pattern = TestPattern::MovingSpot;
            {
                QMutexLocker locker(&m_mutex);
                pattern = m_pattern;
                exposureMs = m_exposureMs;
                roiX = m_roiX;
                roiY = m_roiY;
                roiWidth = m_roiWidth;
                roiHeight = m_roiHeight;
                gain = m_gain;
                binning = m_binning;
            }
            const Clock::time_point exposureStart = Clock::now();
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(exposureMs));
            // The light adds its level for the part of the exposure it was on
            const double lamp = m_light ? m_light->levelMs(exposureStart, Clock::now()) / exposureMs : 0.0;

            // A single capture checked only that the acquisition was not running, so a preview started
            // meanwhile read out on its thread at the same time and both wrote the buffers below
            QMutexLocker readout(&m_readoutMutex);
            ImageFrame frame;
            frame.cameraId = m_id;
            frame.width = roiWidth;
            frame.height = roiHeight;
            frame.stride = roiWidth * 2;
            frame.bitsPerSample = kBitsPerSample;
            frame.pixelFormat = ImagePixelFormat::Mono16;
            frame.frameIndex = m_frameIndex++;
            frame.timestampNs = scopeone::core::timestampNs();
            frame.sourceRoiX = roiX;
            frame.sourceRoiY = roiY;
            frame.sourceRoiWidth = roiWidth;
            frame.sourceRoiHeight = roiHeight;
            frame.bytes.resize(static_cast<qsizetype>(frame.stride) * roiHeight);

            // The signal grows with the exposure and the gain, 16 counts of the 12-bit sensor for each level of
            // the pattern at the default exposure, and the shot noise of the sensor is drawn around it. A binned
            // pixel sums the light of binning x binning sensor pixels.
            const int sensorWidth = roiWidth * binning;
            m_patterns->render(pattern, frame.frameIndex, m_zUm ? m_zUm->load() : 0.0,
                               m_xUm ? m_xUm->load() : 0.0, m_yUm ? m_yUm->load() : 0.0,
                               roiX * binning, roiY * binning,
                               sensorWidth, roiHeight * binning, m_intensities);
            const double scale = 16.0 * gain * exposureMs / 10.0;
            const double maximum = static_cast<double>((1 << kBitsPerSample) - 1);
            auto* pixels = reinterpret_cast<quint16*>(frame.bytes.data());
            for (int index = 0; index < roiWidth * roiHeight; ++index)
            {
                const int x = index % roiWidth * binning;
                const int y = index / roiWidth * binning;
                double light = lamp * binning * binning;
                for (int row = y; row < y + binning; ++row)
                {
                    for (int column = x; column < x + binning; ++column)
                    {
                        light += m_intensities[static_cast<std::size_t>(row) * sensorWidth + column];
                    }
                }
                const double counts = scale * light;
                std::normal_distribution<double> noise(counts, std::sqrt(std::max(counts, 1.0)));
                pixels[index] = static_cast<quint16>(std::clamp(noise(m_random), 0.0, maximum));
            }
            return frame;
        }

    private:
        void clearRoiLocked()
        {
            m_roiX = 0;
            m_roiY = 0;
            m_roiWidth = m_sensorWidth / m_binning;
            m_roiHeight = m_sensorHeight / m_binning;
        }

        const QString m_id;
        const std::shared_ptr<const TestPatterns> m_patterns;
        const std::atomic<double>* const m_zUm;
        const std::atomic<double>* const m_xUm;
        const std::atomic<double>* const m_yUm;
        const Light* const m_light;
        const int m_sensorWidth;
        const int m_sensorHeight;
        mutable QMutex m_mutex;
        QMutex m_readoutMutex;
        Camera::FrameSink m_sink;
        double m_exposureMs{10.0};
        int m_gain{1};
        int m_binning{1};
        TestPattern m_pattern{TestPattern::MovingSpot};
        int m_roiX{0};
        int m_roiY{0};
        int m_roiWidth;
        int m_roiHeight;
        quint64 m_frameIndex{0};
        std::vector<double> m_intensities;
        std::minstd_rand m_random{12345};
        std::atomic_bool m_running{false};
        std::thread m_thread;
    };

    constexpr auto kCameraId = "camera";
    constexpr auto kZStageId = "zstage";
    constexpr auto kXYStageId = "xystage";
    constexpr auto kLightId = "light";

    // One camera per device, and a second camera is a second device line of the cfg. The Example
    // Camera has no peripherals and is addressed with an empty device id. The Example Microscope is
    // a hub of the camera, a Z stage and an XY stage, which the camera reads to see a scene in three
    // dimensions, and a light; its calls name the camera, the Z stage, the XY stage or the light. There is one camera
    // either way, so the camera calls do not look at the id.
    class ExampleCameraDevice final : public Device, public Camera, public XYStage, public ZStage, public Hub
    {
    public:
        ExampleCameraDevice(const QString& driverId, const QString& name, int width, int height, bool microscope)
            : m_driverId(driverId)
              , m_name(name)
              , m_microscope(microscope)
              , m_camera(microscope ? QString::fromLatin1(kCameraId) : QString{},
                         std::make_shared<const TestPatterns>(width, height), width, height,
                         microscope ? &m_zUm : nullptr, microscope ? &m_xUm : nullptr,
                         microscope ? &m_yUm : nullptr, microscope ? &m_light : nullptr)
        {
        }

        HardwareProviderDescriptor descriptor() const override
        {
            return {m_driverId, m_name, QStringLiteral("1")};
        }

        QList<HardwareDeviceDescriptor> peripherals() const override
        {
            if (!m_microscope)
            {
                return {};
            }
            HardwareDeviceDescriptor camera;
            camera.deviceId = QString::fromLatin1(kCameraId);
            camera.name = QStringLiteral("Camera");
            camera.kind = HardwareDeviceKind::Camera;
            HardwareDeviceDescriptor zStage;
            zStage.deviceId = QString::fromLatin1(kZStageId);
            zStage.name = QStringLiteral("Z Stage");
            zStage.kind = HardwareDeviceKind::ZStage;
            HardwareDeviceDescriptor light;
            light.deviceId = QString::fromLatin1(kLightId);
            light.name = QStringLiteral("Light");
            light.kind = HardwareDeviceKind::Generic;
            HardwareDeviceDescriptor xyStage;
            xyStage.deviceId = QString::fromLatin1(kXYStageId);
            xyStage.name = QStringLiteral("XY Stage");
            xyStage.kind = HardwareDeviceKind::XYStage;
            return {camera, zStage, light, xyStage};
        }

        // The XY stage travels at 1 mm/s in a straight line, so frames taken on the way show it
        // moving, and a move returns when the stage arrives, as a Micro-Manager stage returns
        // after waitForDevice
        void travelXY(double x, double y)
        {
            const double x0 = m_xUm.load();
            const double y0 = m_yUm.load();
            const double durationMs = std::hypot(x - x0, y - y0) / kXYSpeedUmPerMs;
            const auto start = std::chrono::steady_clock::now();
            for (double t = 0.0; t < durationMs;
                 t = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count())
            {
                m_xUm.store(x0 + (x - x0) * t / durationMs);
                m_yUm.store(y0 + (y - y0) * t / durationMs);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            m_xUm.store(x);
            m_yUm.store(y);
        }

        bool getXYPosition(const QString&, double& x, double& y, QString* errorMessage) const override
        {
            x = m_xUm.load();
            y = m_yUm.load();
            return peripheralAvailable(QStringLiteral("XY stage"), errorMessage);
        }

        bool setRelativeXYPosition(const QString&, double dx, double dy, QString* errorMessage) override
        {
            if (!peripheralAvailable(QStringLiteral("XY stage"), errorMessage))
            {
                return false;
            }
            travelXY(m_xUm.load() + dx, m_yUm.load() + dy);
            return true;
        }

        bool setXYPosition(const QString&, double x, double y, QString* errorMessage) override
        {
            if (!peripheralAvailable(QStringLiteral("XY stage"), errorMessage))
            {
                return false;
            }
            travelXY(x, y);
            return true;
        }

        // The Z stage moves at once
        bool getZPosition(const QString&, double& z, QString* errorMessage) const override
        {
            z = m_zUm.load();
            return peripheralAvailable(QStringLiteral("Z stage"), errorMessage);
        }

        bool setRelativeZPosition(const QString&, double dz, QString* errorMessage) override
        {
            if (!peripheralAvailable(QStringLiteral("Z stage"), errorMessage))
            {
                return false;
            }
            m_zUm.store(m_zUm.load() + dz);
            return true;
        }

        bool setZPosition(const QString&, double z, QString* errorMessage) override
        {
            if (!peripheralAvailable(QStringLiteral("Z stage"), errorMessage))
            {
                return false;
            }
            m_zUm.store(z);
            return true;
        }

        void setFrameSink(FrameSink sink) override
        {
            m_camera.setFrameSink(std::move(sink));
        }

        void setPreviewStateSink(PreviewStateSink sink) override
        {
            QMutexLocker locker(&m_mutex);
            m_previewStateSink = std::move(sink);
        }

        bool startPreview(const QString&) override
        {
            m_camera.start();
            reportPreviewState();
            return true;
        }

        bool stopPreview(const QString&) override
        {
            m_camera.stop();
            reportPreviewState();
            return true;
        }

        bool isPreviewRunning(const QString&) const override
        {
            return m_camera.isRunning();
        }

        bool getExposure(const QString&, double& exposureMs) const override
        {
            exposureMs = m_camera.exposureMs();
            return true;
        }

        bool setExposure(const QString&, double exposureMs) override
        {
            return m_camera.setExposureMs(exposureMs);
        }

        bool getBinning(const QString&, int& binning) const override
        {
            binning = m_camera.binning();
            return true;
        }

        bool getGain(const QString&, double& gain) const override
        {
            gain = m_camera.gain();
            return true;
        }

        bool setROI(const QString&, int x, int y, int width, int height) override
        {
            return m_camera.setRoi(x, y, width, height);
        }

        bool clearROI(const QString&) override
        {
            return m_camera.clearRoi();
        }

        bool getROI(const QString&, int& x, int& y, int& width, int& height) override
        {
            m_camera.roi(x, y, width, height);
            return true;
        }

        // A software trigger: one exposure, read out while the caller waits
        bool snap(const QString&, ImageFrame& frame, int timeoutMs) override
        {
            if (m_camera.isRunning() || m_camera.exposureMs() > timeoutMs)
            {
                return false;
            }
            frame = m_camera.expose();
            return true;
        }

        // The camera has a binning, a gain and a test pattern the user can set, and a sensor temperature it
        // reports
        QStringList listProperties(const QString& deviceId) override
        {
            if (deviceId == QLatin1String(kZStageId) || deviceId == QLatin1String(kXYStageId))
            {
                return {};
            }
            if (deviceId == QLatin1String(kLightId))
            {
                return {QStringLiteral("State"), QStringLiteral("Power")};
            }
            return {QStringLiteral("Binning"), QStringLiteral("Gain"), QStringLiteral("Pattern"),
                    QStringLiteral("SensorTemperature")};
        }

        QString getProperty(const QString& deviceId, const QString& name, bool) override
        {
            if (deviceId == QLatin1String(kZStageId) || deviceId == QLatin1String(kXYStageId))
            {
                return {};
            }
            if (deviceId == QLatin1String(kLightId))
            {
                return name == QStringLiteral("State") ? (m_light.isOn() ? QStringLiteral("On") : QStringLiteral("Off"))
                     : name == QStringLiteral("Power") ? QString::number(m_light.powerPercent())
                                                       : QString{};
            }
            if (name == QStringLiteral("Binning"))
            {
                return QString::number(m_camera.binning());
            }
            if (name == QStringLiteral("Gain"))
            {
                return QString::number(m_camera.gain());
            }
            if (name == QStringLiteral("Pattern"))
            {
                return testPatternName(m_camera.pattern());
            }
            if (name == QStringLiteral("SensorTemperature"))
            {
                return QStringLiteral("-20.0");
            }
            return {};
        }

        bool setProperty(const QString& deviceId,
                         const QString& name,
                         const QString& value,
                         QString* errorMessage) override
        {
            TestPattern pattern = TestPattern::MovingSpot;
            if (deviceId == QLatin1String(kZStageId) || deviceId == QLatin1String(kXYStageId))
            {
                if (errorMessage)
                {
                    *errorMessage = QStringLiteral("The %1 has no properties").arg(deviceId);
                }
                return false;
            }
            if (deviceId == QLatin1String(kLightId))
            {
                return setLightProperty(name, value, errorMessage);
            }
            if (name == QStringLiteral("Pattern") && testPatternFromName(value, pattern))
            {
                m_camera.setPattern(pattern);
                return true;
            }
            bool numeric = false;
            const int number = value.toInt(&numeric);
            if (name == QStringLiteral("Binning") && numeric && m_camera.setBinning(number))
            {
                return true;
            }
            if (name == QStringLiteral("Gain") && numeric && m_camera.setGain(number))
            {
                return true;
            }
            if (errorMessage)
            {
                *errorMessage = name == QStringLiteral("Binning") ? QStringLiteral("Binning must be 1, 2 or 4")
                              : name == QStringLiteral("Gain") ? QStringLiteral("Gain must be an integer from 1 to 16")
                              : name == QStringLiteral("Pattern") ? QStringLiteral("Unknown pattern %1").arg(value)
                                                                  : QStringLiteral("%1 cannot be set").arg(name);
            }
            return false;
        }

        QString getPropertyType(const QString&, const QString& name) override
        {
            return name == QStringLiteral("Binning") || name == QStringLiteral("Gain") ? QStringLiteral("Integer")
                 : name == QStringLiteral("Pattern") || name == QStringLiteral("State") ? QStringLiteral("String")
                                                     : QStringLiteral("Float");
        }

        bool isPropertyReadOnly(const QString&, const QString& name) override
        {
            return name == QStringLiteral("SensorTemperature");
        }

        bool isPropertyPreInit(const QString&, const QString&) override
        {
            return false;
        }

        QStringList getAllowedPropertyValues(const QString&, const QString& name) override
        {
            return name == QStringLiteral("Binning") ? QStringList{QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("4")}
                 : name == QStringLiteral("Pattern") ? testPatternNames()
                 : name == QStringLiteral("State") ? QStringList{QStringLiteral("Off"), QStringLiteral("On")}
                                                     : QStringList{};
        }

        bool hasPropertyLimits(const QString&, const QString& name) override
        {
            return name == QStringLiteral("Gain") || name == QStringLiteral("Power");
        }

        double getPropertyLowerLimit(const QString&, const QString& name) override
        {
            return name == QStringLiteral("Gain") ? 1.0 : 0.0;
        }

        double getPropertyUpperLimit(const QString&, const QString& name) override
        {
            return name == QStringLiteral("Gain") ? 16.0 : name == QStringLiteral("Power") ? 100.0 : 0.0;
        }

    private:
        bool setLightProperty(const QString& name, const QString& value, QString* errorMessage)
        {
            bool numeric = false;
            const double percent = value.toDouble(&numeric);
            if (name == QStringLiteral("State") && (value == QStringLiteral("On") || value == QStringLiteral("Off")))
            {
                m_light.setOn(value == QStringLiteral("On"));
                return true;
            }
            if (name == QStringLiteral("Power") && numeric && m_light.setPowerPercent(percent))
            {
                return true;
            }
            if (errorMessage)
            {
                *errorMessage = name == QStringLiteral("State") ? QStringLiteral("State is On or Off")
                              : name == QStringLiteral("Power") ? QStringLiteral("Power must be from 0 to 100")
                                                                : QStringLiteral("%1 cannot be set").arg(name);
            }
            return false;
        }

        bool peripheralAvailable(const QString& name, QString* errorMessage) const
        {
            if (!m_microscope && errorMessage)
            {
                *errorMessage = QStringLiteral("The Example Camera has no %1").arg(name);
            }
            return m_microscope;
        }

        void reportPreviewState()
        {
            const bool running = m_camera.isRunning();
            PreviewStateSink sink;
            {
                QMutexLocker locker(&m_mutex);
                if (running == m_lastPreviewState)
                {
                    return;
                }
                m_lastPreviewState = running;
                sink = m_previewStateSink;
            }
            if (sink)
            {
                sink(running);
            }
        }

        QString m_driverId;
        QString m_name;
        const bool m_microscope;
        std::atomic<double> m_zUm{0.0};
        std::atomic<double> m_xUm{0.0};
        std::atomic<double> m_yUm{0.0};
        Light m_light;
        ExampleCamera m_camera;
        QMutex m_mutex;
        PreviewStateSink m_previewStateSink;
        bool m_lastPreviewState{false};
    };

    class ExampleCameraDriver final : public QObject,
                                        public scopeone::core::Driver
    {
        Q_OBJECT
        Q_PLUGIN_METADATA(IID ScopeOneDriver_iid FILE "scopeone_driver.json")
        Q_INTERFACES(scopeone::core::Driver)

    public:
        QString driverId() const override
        {
            return QStringLiteral("example.camera");
        }

        QStringList deviceNames() const override
        {
            return {QStringLiteral("Example Camera"), QStringLiteral("Example Microscope")};
        }

        // Pre-init properties: width and height of the sensor
        scopeone::core::DevicePtr createDevice(const QString& name,
                                               const QVariantMap& preInitProperties,
                                               QString* errorMessage) override
        {
            if (errorMessage)
            {
                errorMessage->clear();
            }
            const int width = preInitProperties.value(QStringLiteral("width"), 512).toInt();
            const int height = preInitProperties.value(QStringLiteral("height"), 512).toInt();
            if (!deviceNames().contains(name) || width <= 0 || height <= 0)
            {
                if (errorMessage)
                {
                    *errorMessage = QStringLiteral("width and height must be positive");
                }
                return {};
            }
            return std::make_shared<ExampleCameraDevice>(driverId(), name, width, height,
                                                         name == QStringLiteral("Example Microscope"));
        }
    };
}

#include "ExampleCameraDriver.moc"
