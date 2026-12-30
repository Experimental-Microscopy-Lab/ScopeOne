#include "scopeone/ScopeOneCore.h"
#include "scopeone/Clock.h"
#include "scopeone/Log.h"
#include "scopeone/ImageSceneModel.h"
#include "scopeone/ImageWorkspace.h"
#include "internal/ScanImageAssembler.h"

#include "internal/FrameBufferUtils.h"
#include "internal/FrameDeliveryMode.h"
#include "internal/processing/ProcessingManager.h"
#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/processing/PythonProcessingModule.h"
#include "internal/DriverHostClient.h"
#include "internal/HardwareRuntime.h"
#include "internal/ScopeOneProvider.h"
#include "internal/CameraFrameDelivery.h"
#include "internal/RecordingManager.h"
#include "internal/SkillManager.h"
#include "internal/StageMosaicManager.h"
#include "internal/DaqDeviceManager.h"
#include "internal/SignalSourceManager.h"
#include <scopewriter/ScopeWriter.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMetaObject>
#include <QRegularExpression>
#include <QMutex>
#include <QStringList>
#include <QSysInfo>
#include <QSettings>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>
#include <QWaitCondition>
#include <QtConcurrent>
#include <opencv2/core/version.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <iterator>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace
{
    std::atomic<quint64> s_imageOpenCounter{1};

    // The Python scripts the user added, in the settings beside the interpreter of the Settings dialog
    const QString kPythonScriptsKey = QStringLiteral("Python/Scripts");

    // Detect the standard 64 bit Micro-Manager installation
    QString detectedMicroManagerDirectory()
    {
#ifdef Q_OS_WIN
        const QString programFiles = qEnvironmentVariable("ProgramFiles");
        if (programFiles.isEmpty())
        {
            return {};
        }
        const QDir directory(QDir(programFiles).filePath(QStringLiteral("Micro-Manager-2.0")));
        if (directory.exists()
            && !directory.entryList({QStringLiteral("mmgr_dal_*.dll")}, QDir::Files).isEmpty())
        {
            return QDir::cleanPath(directory.absolutePath());
        }
#endif
        return {};
    }

    struct ImageOpenTask
    {
        QString filePath;
        QString displayName;
        QString sourceId;
        std::vector<scopeone::core::ImageFrame> slices;
        QString errorMessage;
        int channels{0};
        int zSlices{0};
        int frames{0};
        QString order;
    };

    // The text in the ImageDescription tag of the first image of a TIFF file, which holds the
    // OME or ImageJ description of its axes. Empty for other files.
    QString tiffDescription(const QString& filePath)
    {
        QFile file(filePath);
        if (!file.open(QIODevice::ReadOnly))
        {
            return {};
        }
        const QByteArray head = file.read(16);
        if (head.size() < 8)
        {
            return {};
        }
        const bool little = head.startsWith("II");
        if (!little && !head.startsWith("MM"))
        {
            return {};
        }
        const auto number = [little](const QByteArray& bytes, int offset, int size) -> quint64
        {
            quint64 value = 0;
            for (int i = 0; i < size; ++i)
            {
                const int index = little ? offset + size - 1 - i : offset + i;
                value = (value << 8) | static_cast<quint8>(bytes.at(index));
            }
            return value;
        };
        const int version = static_cast<int>(number(head, 2, 2));
        const bool big = version == 43;
        if (version != 42 && !big)
        {
            return {};
        }
        const quint64 ifd = big ? number(head, 8, 8) : number(head, 4, 4);
        if (!file.seek(static_cast<qint64>(ifd)))
        {
            return {};
        }
        const int countSize = big ? 8 : 2;
        const int entrySize = big ? 20 : 12;
        const QByteArray countBytes = file.read(countSize);
        if (countBytes.size() < countSize)
        {
            return {};
        }
        const quint64 entries = number(countBytes, 0, countSize);
        for (quint64 i = 0; i < entries && i < 4096; ++i)
        {
            const QByteArray entry = file.read(entrySize);
            if (entry.size() < entrySize)
            {
                return {};
            }
            if (number(entry, 0, 2) != 270)
            {
                continue;
            }
            const quint64 length = big ? number(entry, 4, 8) : number(entry, 4, 4);
            const int inlineSize = big ? 8 : 4;
            if (length <= static_cast<quint64>(inlineSize))
            {
                return QString::fromLatin1(entry.mid(big ? 12 : 8, static_cast<int>(length))).remove(QChar(0));
            }
            const quint64 offset = big ? number(entry, 12, 8) : number(entry, 8, 4);
            if (length > 16u * 1024 * 1024 || !file.seek(static_cast<qint64>(offset)))
            {
                return {};
            }
            return QString::fromUtf8(file.read(static_cast<qint64>(length))).remove(QChar(0));
        }
        return {};
    }

    // Reads the numbers of channels, Z positions and time points from an OME or ImageJ description,
    // and keeps them when they fill the planes of the file
    void readStackShape(const QString& filePath, size_t planeCount, ImageOpenTask& task)
    {
        const QString text = tiffDescription(filePath);
        if (text.isEmpty())
        {
            return;
        }
        int channels = 0;
        int slices = 0;
        int frames = 0;
        QString order = QStringLiteral("TZC");
        const auto integerAfter = [&text](const QString& pattern) -> int
        {
            const QRegularExpressionMatch match = QRegularExpression(pattern).match(text);
            return match.hasMatch() ? match.captured(1).toInt() : 0;
        };
        if (text.contains(QStringLiteral("<OME")))
        {
            channels = integerAfter(QStringLiteral("SizeC=\"(\\d+)\""));
            slices = integerAfter(QStringLiteral("SizeZ=\"(\\d+)\""));
            frames = integerAfter(QStringLiteral("SizeT=\"(\\d+)\""));
            const QRegularExpressionMatch match =
                QRegularExpression(QStringLiteral("DimensionOrder=\"XY([CZT]{3})\"")).match(text);
            if (match.hasMatch())
            {
                // The file lists the axes from the fastest to the slowest
                order = QString(match.captured(1)).last(1) + match.captured(1).mid(1, 1) + match.captured(1).first(1);
            }
        }
        else if (text.startsWith(QStringLiteral("ImageJ=")))
        {
            channels = integerAfter(QStringLiteral("channels=(\\d+)"));
            slices = integerAfter(QStringLiteral("slices=(\\d+)"));
            frames = integerAfter(QStringLiteral("frames=(\\d+)"));
        }
        channels = qMax(1, channels);
        slices = qMax(1, slices);
        frames = qMax(1, frames);
        if (static_cast<size_t>(channels) * slices * frames != planeCount)
        {
            return;
        }
        task.channels = channels;
        task.zSlices = slices;
        task.frames = frames;
        task.order = order;
    }

    // The images that an OME description lists, with the planes of each following those of the one
    // before. Empty unless there are several and they fill the planes of the file.
    QList<scopeone::core::ScopeOneCore::ImageSeries> omeSeries(const QString& text, size_t planeCount)
    {
        QList<scopeone::core::ScopeOneCore::ImageSeries> series;
        if (!text.contains(QStringLiteral("<OME")))
        {
            return series;
        }
        QRegularExpressionMatchIterator images = QRegularExpression(
            QStringLiteral("<Image\\b([^>]*)>(.*?)</Image>"), QRegularExpression::DotMatchesEverythingOption)
            .globalMatch(text);
        int first = 0;
        while (images.hasNext())
        {
            const QRegularExpressionMatch image = images.next();
            const QRegularExpressionMatch pixels = QRegularExpression(QStringLiteral("<Pixels\\b([^>]*)>"))
                .match(image.captured(2));
            if (!pixels.hasMatch())
            {
                return {};
            }
            const QString attributes = pixels.captured(1);
            const auto integer = [&attributes](const QString& name)
            {
                const QRegularExpressionMatch match =
                    QRegularExpression(QStringLiteral("\\b%1=\"(\\d+)\"").arg(name)).match(attributes);
                return match.hasMatch() ? match.captured(1).toInt() : 1;
            };
            scopeone::core::ScopeOneCore::ImageSeries entry;
            const QRegularExpressionMatch name =
                QRegularExpression(QStringLiteral("\\bName=\"([^\"]*)\"")).match(image.captured(1));
            entry.name = name.hasMatch() ? name.captured(1) : QStringLiteral("Image %1").arg(series.size() + 1);
            entry.shape.channels = qMax(1, integer(QStringLiteral("SizeC")));
            entry.shape.slices = qMax(1, integer(QStringLiteral("SizeZ")));
            entry.shape.frames = qMax(1, integer(QStringLiteral("SizeT")));
            const QRegularExpressionMatch order =
                QRegularExpression(QStringLiteral("DimensionOrder=\"XY([CZT]{3})\"")).match(attributes);
            if (order.hasMatch())
            {
                const QString letters = order.captured(1);
                entry.shape.order = letters.last(1) + letters.mid(1, 1) + letters.first(1);
            }
            entry.firstPlane = first;
            entry.planeCount = entry.shape.channels * entry.shape.slices * entry.shape.frames;
            first += entry.planeCount;
            series.append(entry);
        }
        if (series.size() < 2 || static_cast<size_t>(first) != planeCount)
        {
            return {};
        }
        return series;
    }

    scopeone::core::ImageFrame convertOpenedImage(
        const cv::Mat& image,
        const QString& sourceId)
    {
        scopeone::core::ImageFrame frame;
        cv::Mat gray;
        if (image.channels() == 1)
        {
            gray = image;
        }
        else if (image.channels() == 4)
        {
            cv::cvtColor(image, gray, cv::COLOR_BGRA2GRAY);
        }
        else
        {
            cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);
        }

        if (gray.depth() == CV_8U)
        {
            frame.bitsPerSample = 8;
            frame.pixelFormat = scopeone::core::ImagePixelFormat::Mono8;
            frame.stride = static_cast<int>(gray.step);
            frame.bytes = QByteArray(reinterpret_cast<const char*>(gray.data),
                                     static_cast<qsizetype>(gray.total() * gray.elemSize()));
        }
        else
        {
            cv::Mat gray16;
            if (gray.depth() == CV_16U)
            {
                gray16 = gray;
            }
            else
            {
                gray.convertTo(gray16, CV_16U);
            }
            frame.bitsPerSample = 16;
            frame.pixelFormat = scopeone::core::ImagePixelFormat::Mono16;
            frame.stride = static_cast<int>(gray16.step);
            frame.bytes = QByteArray(reinterpret_cast<const char*>(gray16.data),
                                     static_cast<qsizetype>(gray16.total() * gray16.elemSize()));
        }
        frame.cameraId = sourceId;
        frame.width = gray.cols;
        frame.height = gray.rows;
        return frame;
    }

    bool readImageSlices(const QString& filePath,
                         const QString& sourceId,
                         std::vector<scopeone::core::ImageFrame>& slices,
                         const std::function<void(size_t, size_t)>& progress,
                         size_t firstPage = 0,
                         size_t pageCount = 0)
    {
        constexpr size_t kImageReadBatchSize = 8;
        const size_t pagesInFile = cv::imcount(filePath.toStdString(), cv::IMREAD_UNCHANGED);
        if (pagesInFile == 0 || firstPage >= pagesInFile)
        {
            return false;
        }
        const size_t sliceCount = pageCount == 0 ? pagesInFile - firstPage
                                                 : (std::min)(pageCount, pagesInFile - firstPage);

        slices.reserve(sliceCount);
        for (size_t offset = 0; offset < sliceCount; offset += kImageReadBatchSize)
        {
            const size_t start = firstPage + offset;
            std::vector<cv::Mat> images;
            const int count = static_cast<int>((std::min)(kImageReadBatchSize, sliceCount - offset));
            if (!cv::imreadmulti(filePath.toStdString(),
                                 images,
                                 static_cast<int>(start),
                                 count,
                                 cv::IMREAD_UNCHANGED))
            {
                return false;
            }
            for (const cv::Mat& image : images)
            {
                slices.push_back(convertOpenedImage(image, sourceId));
                progress(slices.size(), sliceCount);
            }
        }
        return !slices.empty();
    }

    // Histogram bins are fixed to keep UI cost stable
    constexpr int kHistogramBinCount = 256;
    // Auto stretch ignores a small tail on each side
    constexpr double kHistogramAutoStretchIgnoredQuantile = 0.001;
    // Histogram refresh is throttled to keep preview responsive
    constexpr qint64 kHistogramRefreshIntervalMs = 250;
    // Live line profiles update fast enough for interaction without following camera rate
    constexpr qint64 kLineProfileRefreshIntervalMs = 16;
    struct OfflineProcessingResult
    {
        QList<scopeone::core::ImageFrame> frames;
        scopeone::core::ExperimentPlan plan;
        QString errorMessage;
        bool canceled{false};
    };

    // Convert a histogram bin to its lower source value
    int histogramBinLowerValue(int binIndex, int maxValue)
    {
        if (maxValue <= 0 || binIndex <= 0)
        {
            return 0;
        }
        const qint64 numerator = static_cast<qint64>(binIndex) * (maxValue + 1);
        return qBound(0, static_cast<int>(numerator / kHistogramBinCount), maxValue);
    }

    // Convert a histogram bin to its upper source value
    int histogramBinUpperValue(int binIndex, int maxValue)
    {
        if (maxValue <= 0)
        {
            return 0;
        }
        const qint64 numerator = static_cast<qint64>(binIndex + 1) * (maxValue + 1);
        return qBound(0, static_cast<int>((numerator - 1) / kHistogramBinCount), maxValue);
    }

    // Estimate display levels while ignoring small outlier tails
    void computeAutoLevels(scopeone::core::ScopeOneCore::HistogramStats& stats)
    {
        stats.autoMinLevel = 0;
        stats.autoMaxLevel = stats.maxValue > 0 ? stats.maxValue : 255;
        if (stats.totalPixels <= 0 || stats.histogram.empty())
        {
            return;
        }

        const double outlierPixels = stats.totalPixels * kHistogramAutoStretchIgnoredQuantile;

        qint64 cumulative = 0;
        for (int i = 0; i < static_cast<int>(stats.histogram.size()); ++i)
        {
            cumulative += stats.histogram[static_cast<size_t>(i)];
            if (cumulative > outlierPixels)
            {
                stats.autoMinLevel = histogramBinLowerValue(i, stats.maxValue);
                break;
            }
        }

        cumulative = 0;
        for (int i = static_cast<int>(stats.histogram.size()) - 1; i >= 0; --i)
        {
            cumulative += stats.histogram[static_cast<size_t>(i)];
            if (cumulative > outlierPixels)
            {
                stats.autoMaxLevel = histogramBinUpperValue(i, stats.maxValue);
                break;
            }
        }

        const int rangeMin = 0;
        const int rangeMax = stats.maxValue > 0 ? stats.maxValue : 255;
        if (stats.autoMaxLevel - stats.autoMinLevel < 2)
        {
            const int mid = (stats.autoMinLevel + stats.autoMaxLevel) / 2;
            if (mid <= rangeMin)
            {
                stats.autoMinLevel = rangeMin;
                stats.autoMaxLevel = qMin(rangeMax, rangeMin + 2);
            }
            else if (mid >= rangeMax)
            {
                stats.autoMaxLevel = rangeMax;
                stats.autoMinLevel = qMax(rangeMin, rangeMax - 2);
            }
            else
            {
                stats.autoMinLevel = mid - 1;
                stats.autoMaxLevel = mid + 1;
            }
        }
    }

    // Build the cache key for raw and processed histogram layers
    QString histogramLayerKey(const QString& cameraId, bool processed)
    {
        return processed
                   ? scopeone::core::ScopeOneCore::processedLayerKey(cameraId)
                   : scopeone::core::ScopeOneCore::rawLayerKey(cameraId);
    }

    // Derive a stable metadata file name from the recording base name
    QString recordingMetadataFileName(const QString& baseName)
    {
        const QString trimmedBaseName = baseName.trimmed();
        if (trimmedBaseName.isEmpty())
        {
            return QStringLiteral("recording_metadata.json");
        }
        return trimmedBaseName + QStringLiteral("_metadata.json");
    }

    // Points a plan at the file format and place that a save asks for
    void applySaveOptions(const scopeone::core::ScopeOneCore::RecordingSaveOptions& saveOptions,
                          scopeone::core::ExperimentPlan& plan)
    {
        plan.format = saveOptions.format;
        plan.enableCompression = saveOptions.enableCompression;
        plan.compressionLevel = saveOptions.compressionLevel;
        if (!saveOptions.saveDir.trimmed().isEmpty())
        {
            plan.saveDir = saveOptions.saveDir;
        }
        if (!saveOptions.baseName.trimmed().isEmpty())
        {
            plan.baseName = saveOptions.baseName;
        }
        plan.metadataFileName = recordingMetadataFileName(plan.baseName);
    }

    template <typename Operation>
    // Apply camera changes while active previews are temporarily stopped
    bool withSuspendedPreviews(scopeone::core::ScopeOneCore* core, const QStringList& cameraIds, Operation&& operation)
    {
        for (const QString& cameraId : cameraIds)
        {
            core->stopPreview(cameraId);
        }
        const bool ok = operation();
        for (const QString& cameraId : cameraIds)
        {
            core->startPreview(cameraId);
        }
        return ok;
    }

    // Compute intensity statistics for mono preview frames
    bool computeHistogramStatsInternal(const scopeone::core::ImageFrame& frame,
                                       scopeone::core::ScopeOneCore::HistogramStats& stats)
    {
        if (!frame.isValid())
        {
            return false;
        }

        const qint64 totalPixels64 = static_cast<qint64>(frame.width) * static_cast<qint64>(frame.height);
        if (totalPixels64 <= 0 || totalPixels64 > (std::numeric_limits<int>::max)())
        {
            return false;
        }
        const int totalPixels = static_cast<int>(totalPixels64);
        const bool mono16 = frame.isMono16();

        stats = scopeone::core::ScopeOneCore::HistogramStats{};
        stats.totalPixels = totalPixels;
        stats.bitDepth = frame.bitsPerSample;
        stats.maxValue = frame.maxValue();
        stats.histogram.assign(kHistogramBinCount, 0);

        const uchar* bytes = reinterpret_cast<const uchar*>(frame.bytes.constData());
        quint64 sum = 0;
        quint64 sumSq = 0;
        int minimum = (std::numeric_limits<int>::max)();
        int maximum = 0;

        if (mono16)
        {
            const int histogramShift = stats.bitDepth - 8;
            for (int y = 0; y < frame.height; ++y)
            {
                const quint16* row = reinterpret_cast<const quint16*>(bytes + static_cast<qint64>(y) * frame.stride);
                for (int x = 0; x < frame.width; ++x)
                {
                    const int value = static_cast<int>(row[x]);
                    const int bin = histogramShift >= 0
                                        ? value >> histogramShift
                                        : value << -histogramShift;
                    sum += static_cast<quint64>(value);
                    sumSq += static_cast<quint64>(value) * static_cast<quint64>(value);
                    minimum = (std::min)(minimum, value);
                    maximum = (std::max)(maximum, value);
                    stats.histogram[static_cast<size_t>(
                        qBound(0, bin, kHistogramBinCount - 1))] += 1;
                }
            }
        }
        else
        {
            for (int y = 0; y < frame.height; ++y)
            {
                const uchar* row = bytes + static_cast<qint64>(y) * frame.stride;
                for (int x = 0; x < frame.width; ++x)
                {
                    const int value = static_cast<int>(row[x]);
                    sum += static_cast<quint64>(value);
                    sumSq += static_cast<quint64>(value) * static_cast<quint64>(value);
                    minimum = (std::min)(minimum, value);
                    maximum = (std::max)(maximum, value);
                    stats.histogram[static_cast<size_t>(value)] += 1;
                }
            }
        }

        stats.minVal = static_cast<double>(minimum);
        stats.maxVal = static_cast<double>(maximum);
        stats.mean = static_cast<double>(sum) / totalPixels;
        const double variance = static_cast<double>(sumSq) / totalPixels
                                - (stats.mean * stats.mean);
        stats.stdDev = std::sqrt((std::max)(0.0, variance));
        computeAutoLevels(stats);
        return true;
    }

    // Read one mono sample from a frame at image coordinates
    bool sampleFrameValue(const scopeone::core::ImageFrame& frame,
                          const QPoint& point,
                          int& value)
    {
        if (!frame.isValid()
            || point.x() < 0 || point.y() < 0
            || point.x() >= frame.width || point.y() >= frame.height)
        {
            return false;
        }

        const char* rowData = frame.bytes.constData() + static_cast<qint64>(frame.stride) * point.y();
        value = frame.isMono8()
                    ? static_cast<int>(reinterpret_cast<const uchar*>(rowData)[point.x()])
                    : static_cast<int>(reinterpret_cast<const quint16*>(rowData)[point.x()]);
        return true;
    }

    template <typename Sampler>
    // Sample a straight line through an image using the supplied sampler
    bool sampleLine(const QPoint& start, const QPoint& end, QVector<int>& values, Sampler&& sampler)
    {
        const int dx = end.x() - start.x();
        const int dy = end.y() - start.y();
        const int steps = qMax(qAbs(dx), qAbs(dy));
        values.clear();
        values.reserve(steps + 1);
        for (int i = 0; i <= steps; ++i)
        {
            const double t = (steps == 0) ? 0.0 : static_cast<double>(i) / static_cast<double>(steps);
            const QPoint point(qRound(start.x() + dx * t), qRound(start.y() + dy * t));
            int value = 0;
            if (sampler(point, value))
            {
                values.push_back(value);
            }
        }
        return !values.isEmpty();
    }

    // Translate the load result of the runtime into the public facade result
    scopeone::core::ScopeOneCore::LoadConfigResult toFacadeLoadConfigResult(
        const scopeone::core::internal::ConfigurationLoadResult& result)
    {
        scopeone::core::ScopeOneCore::LoadConfigResult facade;
        facade.cameraIds = result.cameraIds;
        facade.failedDevices = result.failedDevices;
        facade.successCount = result.successCount;
        facade.failCount = result.failCount;
        facade.skippedCameraCount = result.skippedCameraCount;
        facade.foundCamera = result.foundCamera;
        facade.devices = result.devices;
        return facade;
    }

    struct ConfigurationTaskResult
    {
        bool success{false};
        scopeone::core::internal::ConfigurationLoadResult loadResult;
        QString errorMessage;
    };

    struct StageTaskResult
    {
        bool success{false};
        QString errorMessage;
        QJsonObject position;
    };

    // Capture cached device properties for recording metadata
    QJsonObject buildDevicePropertyMetadata(const scopeone::core::ScopeOneCore& core)
    {
        QStringList deviceLabels = core.loadedDevices();
        deviceLabels.removeDuplicates();
        deviceLabels.sort(Qt::CaseInsensitive);

        QJsonObject devicePropertiesObject;
        for (const QString& deviceLabel : deviceLabels)
        {
            const QString trimmedDeviceLabel = deviceLabel.trimmed();
            if (trimmedDeviceLabel.isEmpty())
            {
                continue;
            }

            QJsonObject propertyValuesObject;
            const QList<scopeone::core::ScopeOneCore::DevicePropertyInfo> properties =
                core.deviceProperties(trimmedDeviceLabel, true);
            for (const auto& property : properties)
            {
                const QString propertyName = property.name().trimmed();
                if (propertyName.isEmpty())
                {
                    continue;
                }
                propertyValuesObject.insert(propertyName, property.value());
            }
            devicePropertiesObject.insert(trimmedDeviceLabel, propertyValuesObject);
        }

        return devicePropertiesObject;
    }

    // The modules among ids that a step of the shared pipeline or of a camera's own one uses
    QStringList usedProcessingModules(const scopeone::core::ScopeOneCore& core, const QStringList& ids)
    {
        QStringList pipelines = core.camerasWithOwnProcessingPipeline();
        pipelines.prepend(QString());
        QStringList used;
        for (const QString& cameraId : std::as_const(pipelines))
        {
            for (const auto& module : core.processingModules(cameraId))
            {
                if (ids.contains(module.id()) && !used.contains(module.id()))
                {
                    used.append(module.id());
                }
            }
        }
        return used;
    }

}

namespace scopeone::core
{
    using scopeone::core::internal::ProcessingManager;
    using scopeone::core::internal::HardwareRuntime;
    using scopeone::core::internal::ProcessingPipelineDefinition;
    using scopeone::core::internal::RecordingManager;
    using scopeone::core::internal::SkillManager;
    using scopeone::core::internal::StageMosaicManager;

    void ScopeOneCore::FrameGraph::clear()
    {
        m_rawFrames.clear();
        m_processedFrames.clear();
        m_toolFrames.clear();
        m_staticFrames.clear();
        m_externalFrames.clear();
    }

    ImageFrame ScopeOneCore::FrameGraph::publishLatest(FrameGraphStream stream,
                                                        const ImageFrame& frame)
    {
        return publishLatest(stream, frame.cameraId, frame);
    }

    ImageFrame ScopeOneCore::FrameGraph::publishLatest(FrameGraphStream stream,
                                                        const QString& sourceId,
                                                        const ImageFrame& frame)
    {
        const QString trimmedSourceId = sourceId.trimmed();
        if (!frame.isValid() || trimmedSourceId.isEmpty())
        {
            return {};
        }

        ImageFrame storedFrame(frame);
        storedFrame.cameraId = trimmedSourceId;
        latestMap(stream).insert(trimmedSourceId, storedFrame);
        return storedFrame;
    }

    ImageFrame ScopeOneCore::FrameGraph::latest(FrameGraphStream stream, const QString& sourceId) const
    {
        const QString trimmedSourceId = sourceId.trimmed();
        if (trimmedSourceId.isEmpty())
        {
            return {};
        }

        const auto it = latestMap(stream).constFind(trimmedSourceId);
        return it != latestMap(stream).constEnd() ? it.value() : ImageFrame{};
    }

    void ScopeOneCore::FrameGraph::remove(FrameGraphStream stream, const QString& sourceId)
    {
        latestMap(stream).remove(sourceId.trimmed());
    }

    void ScopeOneCore::FrameGraph::clear(FrameGraphStream stream)
    {
        latestMap(stream).clear();
    }

    QHash<QString, ImageFrame>& ScopeOneCore::FrameGraph::latestMap(FrameGraphStream stream)
    {
        return const_cast<QHash<QString, ImageFrame>&>(std::as_const(*this).latestMap(stream));
    }

    const QHash<QString, ImageFrame>& ScopeOneCore::FrameGraph::latestMap(FrameGraphStream stream) const
    {
        if (stream == FrameGraphStream::Processed)
        {
            return m_processedFrames;
        }
        if (stream == FrameGraphStream::Static)
        {
            return m_staticFrames;
        }
        if (stream == FrameGraphStream::Tool)
        {
            return m_toolFrames;
        }
        if (stream == FrameGraphStream::External)
        {
            return m_externalFrames;
        }
        return m_rawFrames;
    }

    // A recipe read from JSON holds whole numbers as qlonglong and may hold an integral double, so
    // requiring the same type rejected every module whose parameters come back that way; numbers
    // compare by value, everything else by type and value
    static bool equalCanonicalParameter(const QVariant& actual, const QVariant& expected)
    {
        const auto integer = [](const QVariant& value)
        {
            const int id = value.metaType().id();
            return id == QMetaType::Int || id == QMetaType::LongLong
                || id == QMetaType::UInt || id == QMetaType::ULongLong;
        };
        const auto number = [&integer](const QVariant& value)
        {
            // CUDA modules return floats, which recipes read back as JSON numbers.
            return integer(value) || value.metaType().id() == QMetaType::Double
                || value.metaType().id() == QMetaType::Float;
        };
        if (integer(actual) && integer(expected))
        {
            return actual.toLongLong() == expected.toLongLong() && actual.toULongLong() == expected.toULongLong();
        }
        if (number(actual) && number(expected))
        {
            return actual.toDouble() == expected.toDouble();
        }
        return actual.metaType().id() == expected.metaType().id()
            && actual == expected;
    }

    static bool equalCanonicalParameters(const QVariantMap& actual, const QVariantMap& expected)
    {
        if (actual.size() != expected.size())
        {
            return false;
        }
        for (auto it = expected.constBegin(); it != expected.constEnd(); ++it)
        {
            const auto actualIt = actual.constFind(it.key());
            if (actualIt == actual.constEnd()
                || !equalCanonicalParameter(actualIt.value(), it.value()))
            {
                return false;
            }
        }
        return true;
    }

    // Return a stored frame from memory or saved disk output
    ImageFrame RecordingSessionData::imageFrameAt(const QString& cameraId, int index) const
    {
        const QString trimmedCameraId = cameraId.trimmed();
        const ImageFrame* frame = frameAt(trimmedCameraId, index);
        return frame ? *frame : outputImageFrameAt(trimmedCameraId, index);
    }

    // Build a frame-backed recording session for gallery and save sinks
    std::shared_ptr<ScopeOneCore::RecordingSessionData> RecordingSessionData::fromImageFrames(
        const QList<ImageFrame>& frames,
        const ExperimentPlan& capturePlan)
    {
        auto session = std::make_shared<RecordingSessionData>();
        ExperimentPlan framePlan = capturePlan;
        framePlan.streamToDisk = false;
        framePlan.burstMode = false;
        framePlan.targetBursts = 1;
        if (framePlan.experimentId.trimmed().isEmpty())
        {
            framePlan.experimentId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        }

        QList<ImageFrame> normalizedFrames;
        normalizedFrames.reserve(frames.size());
        QHash<QString, int> cameraFrameCounts;
        for (const ImageFrame& frame : frames)
        {
            const QString cameraId = frame.cameraId.trimmed();
            if (!frame.isValid() || cameraId.isEmpty())
            {
                continue;
            }
            if (!framePlan.cameraIds.contains(cameraId))
            {
                framePlan.cameraIds.append(cameraId);
            }
            ImageFrame normalizedFrame(frame);
            normalizedFrame.cameraId = cameraId;
            if (normalizedFrame.timestampNs == 0)
            {
                normalizedFrame.timestampNs =
                    timestampNs();
            }
            normalizedFrames.append(std::move(normalizedFrame));
            cameraFrameCounts[cameraId] += 1;
        }
        for (auto it = cameraFrameCounts.constBegin(); it != cameraFrameCounts.constEnd(); ++it)
        {
            framePlan.framesPerBurst = qMax(framePlan.framesPerBurst, it.value());
        }
        session->setCapturePlan(framePlan);
        if (normalizedFrames.isEmpty())
        {
            return {};
        }
        for (const ImageFrame& frame : normalizedFrames)
        {
            session->appendImageFrame(frame);
        }
        QHash<QString, int> timeIndices;
        quint64 sequenceIndex = 0;
        quint64 firstTimestampNs = (std::numeric_limits<quint64>::max)();
        quint64 lastTimestampNs = 0;
        for (const ImageFrame& frame : normalizedFrames)
        {
            const QString& cameraId = frame.cameraId;
            AcquisitionEventRecord record;
            record.event.sequenceIndex = sequenceIndex++;
            record.event.timeIndex = timeIndices[cameraId]++;
            record.event.exposureMs = framePlan.exposureMs;
            record.event.cameraIds = QStringList{cameraId};
            record.startedTimestampNs = frame.timestampNs;
            record.completedTimestampNs = record.startedTimestampNs;
            record.succeeded = true;
            record.frames.insert(cameraId, frameRecordFromImageFrame(frame));
            session->appendEventRecord(record);
            firstTimestampNs = (std::min)(firstTimestampNs, record.startedTimestampNs);
            lastTimestampNs = (std::max)(lastTimestampNs, record.completedTimestampNs);
        }
        if (sequenceIndex > 0)
        {
            session->setStartedTimestampNs(firstTimestampNs);
            session->setRunState(ExperimentRunState::Completed, lastTimestampNs);
        }
        session->prepareForSave(false);
        return session;
    }

    // Return one buffered frame by camera and index
    const ImageFrame* RecordingSessionData::frameAt(const QString& cameraId, int index) const
    {
        const auto it = m_frames.constFind(cameraId.trimmed());
        if (it == m_frames.constEnd()
            || index < 0
            || index >= static_cast<int>(it.value().size()))
        {
            return nullptr;
        }
        return &it.value().at(static_cast<size_t>(index));
    }

    // Read one frame from a saved output file
    ImageFrame RecordingSessionData::outputImageFrameAt(const QString& cameraId, int index) const
    {
        if (index < 0)
        {
            return {};
        }

        const auto manifestIt = m_manifest.output.files.constFind(cameraId);
        if (manifestIt == m_manifest.output.files.constEnd())
        {
            return {};
        }
        const RecordingFileManifest& fileManifest = manifestIt.value();
        if (fileManifest.framesWritten > 0 && index >= fileManifest.framesWritten)
        {
            return {};
        }
        if (fileManifest.rawPath.isEmpty())
        {
            return {};
        }

        const bool omeFormat = m_manifest.plan.format == RecordingFormat::OmeTiff
            || m_manifest.plan.format == RecordingFormat::OmeZarr;
        const AcquisitionEventRecord* selectedRecord = nullptr;
        if (omeFormat)
        {
            int storedFrameIndex = 0;
            for (const AcquisitionEventRecord& record : m_manifest.events)
            {
                if (!record.succeeded || !record.frames.contains(cameraId))
                {
                    continue;
                }
                if (storedFrameIndex++ == index)
                {
                    selectedRecord = &record;
                    break;
                }
            }
            if (!selectedRecord)
            {
                return {};
            }
        }

        scopewriter::DatasetFrameLocation location;
        location.frameIndex = static_cast<std::uint64_t>(index);
#if defined(_WIN32)
        location.dataPath = std::filesystem::path(fileManifest.rawPath.toStdWString());
        location.frameMetadataPath =
            std::filesystem::path(fileManifest.frameInfoPath.toStdWString());
#else
        location.dataPath = std::filesystem::path(fileManifest.rawPath.toStdString());
        location.frameMetadataPath =
            std::filesystem::path(fileManifest.frameInfoPath.toStdString());
#endif

        switch (m_manifest.plan.format)
        {
        case RecordingFormat::OmeZarr:
        {
            const int positionIndex = selectedRecord->event.positionIndex;
            const bool multiPosition = m_manifest.plan.positions.size() > 1;
            if (positionIndex < 0
                || (multiPosition
                    && positionIndex >= static_cast<int>(m_manifest.plan.positions.size()))
                || (!multiPosition && positionIndex != 0))
            {
                return {};
            }
            QString arrayPath = fileManifest.rawPath;
            if (multiPosition)
            {
                // ScopeWriter names the position groups by index, as bioformats2raw does
                arrayPath = QDir(arrayPath).filePath(QString::number(positionIndex));
            }
            arrayPath = QDir(arrayPath).filePath(QStringLiteral("0"));
#if defined(_WIN32)
            location.dataPath = std::filesystem::path(arrayPath.toStdWString());
#else
            location.dataPath = std::filesystem::path(arrayPath.toStdString());
#endif
            location.format = scopewriter::Format::OmeZarr;
            location.t = static_cast<std::int64_t>(selectedRecord->event.burstIndex)
                    * m_manifest.plan.framesPerBurst
                + selectedRecord->event.timeIndex;
            location.c = selectedRecord->event.channelIndex;
            location.z = selectedRecord->event.zIndex;
            break;
        }
        case RecordingFormat::OmeTiff:
        {
            location.format = scopewriter::Format::OmeTiff;
            const AcquisitionEvent& event = selectedRecord->event;
            location.frameIndex = omePlaneIndex(m_manifest.plan, event);

            if (m_manifest.plan.positions.size() > 1)
            {
                const int positionIndex = event.positionIndex;
                if (positionIndex < 0
                    || positionIndex >= static_cast<int>(m_manifest.plan.positions.size()))
                {
                    return {};
                }
                const QFileInfo rootInfo(fileManifest.rawPath);
                const QString tiffPath = QDir(fileManifest.rawPath).filePath(
                    QStringLiteral("%1_p%2.ome.tiff")
                        .arg(rootInfo.fileName())
                        .arg(positionIndex, 3, 10, QChar('0')));
#if defined(_WIN32)
                location.dataPath = std::filesystem::path(tiffPath.toStdWString());
#else
                location.dataPath = std::filesystem::path(tiffPath.toStdString());
#endif
            }
            break;
        }
        case RecordingFormat::Tiff:
            location.format = scopewriter::Format::Tiff;
            break;
        case RecordingFormat::Binary:
            if (fileManifest.frameInfoPath.isEmpty())
            {
                return {};
            }
            location.format = scopewriter::Format::Binary;
            break;
        }

        scopewriter::DatasetFrame stored;
        std::string datasetError;
        if (!scopewriter::datasetFrame(location, stored, datasetError)
            || (stored.pixelType != scopewriter::PixelType::UInt8
                && stored.pixelType != scopewriter::PixelType::UInt16)
            || stored.metadata.stride > static_cast<std::size_t>(
                (std::numeric_limits<int>::max)())
            || stored.bytes.size() > static_cast<std::size_t>(
                (std::numeric_limits<qsizetype>::max)()))
        {
            return {};
        }

        ImageFrame frame;
        frame.cameraId = QString::fromUtf8(stored.metadata.cameraId);
        if (frame.cameraId.trimmed().isEmpty())
        {
            frame.cameraId = cameraId;
        }
        frame.width = stored.width;
        frame.height = stored.height;
        frame.stride = static_cast<int>(stored.metadata.stride);
        frame.pixelFormat = stored.pixelType == scopewriter::PixelType::UInt8
            ? ImagePixelFormat::Mono8
            : ImagePixelFormat::Mono16;
        frame.bitsPerSample = ImageFrame::normalizedBitsPerSample(
            frame.pixelFormat, stored.significantBits);
        frame.frameIndex = stored.metadata.frameIndex;
        frame.timestampNs = stored.metadata.timestampNs;
        frame.sourceRoiX = stored.metadata.sourceRoiX;
        frame.sourceRoiY = stored.metadata.sourceRoiY;
        frame.sourceRoiWidth = stored.metadata.sourceRoiWidth;
        frame.sourceRoiHeight = stored.metadata.sourceRoiHeight;
        frame.bytes = QByteArray(reinterpret_cast<const char*>(stored.bytes.data()),
                                 static_cast<qsizetype>(stored.bytes.size()));

        if (selectedRecord)
        {
            const FrameRecord& storedMetadata =
                selectedRecord->frames.constFind(cameraId).value();
            frame.frameIndex = storedMetadata.frameIndex;
            frame.timestampNs = storedMetadata.timestampNs;
            frame.bitsPerSample = ImageFrame::normalizedBitsPerSample(
                frame.pixelFormat, storedMetadata.bitsPerSample);
            frame.sourceRoiX = storedMetadata.sourceRoiX;
            frame.sourceRoiY = storedMetadata.sourceRoiY;
            frame.sourceRoiWidth = storedMetadata.sourceRoiWidth;
            frame.sourceRoiHeight = storedMetadata.sourceRoiHeight;
        }
        return frame.isValid() ? frame : ImageFrame{};
    }

    namespace
    {
        thread_local int t_actionScopeDepth = 0;

        QJsonArray configSettingsToJson(const QList<ConfigSetting>& settings)
        {
            QJsonArray array;
            for (const ConfigSetting& setting : settings)
            {
                array.append(QJsonObject{{QStringLiteral("device"), setting.device},
                                         {QStringLiteral("property"), setting.property},
                                         {QStringLiteral("value"), setting.value}});
            }
            return array;
        }

        // The pipeline arguments of the Local API, where the shared pipeline has no camera
        QJsonObject processingParameters(const QString& cameraId, QJsonObject parameters = {})
        {
            if (!cameraId.trimmed().isEmpty())
            {
                parameters.insert(QStringLiteral("cameraId"), cameraId.trimmed());
            }
            return parameters;
        }
    }

    ScopeOneCore::ActionScope::ActionScope()
    {
        ++t_actionScopeDepth;
    }

    ScopeOneCore::ActionScope::~ActionScope()
    {
        --t_actionScopeDepth;
    }

    bool ScopeOneCore::ActionScope::active()
    {
        return t_actionScopeDepth > 0;
    }

    // Logs one operation of the app when it returns, unless an ActionScope was active when it began.
    // It holds a scope itself, so the Core methods the operation calls record nothing. The result is
    // false until done() sets it, so an early return logs a failure.
    class ScopeOneCore::ActionRecord
    {
    public:
        ActionRecord(ScopeOneCore* core,
                     const QString& operation,
                     QJsonObject parameters,
                     QString* errorMessage = nullptr,
                     Coalesce coalesce = Coalesce::None,
                     const QString& target = QString())
            : m_record(!ActionScope::active()),
              m_core(core),
              m_operation(operation),
              m_parameters(std::move(parameters)),
              m_errorMessage(errorMessage),
              m_coalesce(coalesce),
              m_target(target)
        {
        }

        ~ActionRecord()
        {
            if (m_record)
            {
                m_core->recordAction(m_operation, m_parameters, m_success,
                                     m_errorMessage ? *m_errorMessage : QString(), m_coalesce, m_target);
            }
        }

        ActionRecord(const ActionRecord&) = delete;
        ActionRecord& operator=(const ActionRecord&) = delete;

        bool records() const { return m_record; }
        void setParameter(const QString& key, const QJsonValue& value) { m_parameters.insert(key, value); }
        // For an operation that changed nothing
        void skip() { m_record = false; }
        bool done(bool success)
        {
            m_success = success;
            return success;
        }

    private:
        // Before the scope, so it is read before the scope counts
        bool m_record;
        ActionScope m_scope;
        ScopeOneCore* m_core;
        QString m_operation;
        QJsonObject m_parameters;
        QString* m_errorMessage;
        Coalesce m_coalesce;
        QString m_target;
        bool m_success{false};
    };

    struct ScopeOneCore::Managers
    {
        struct PendingProcessedFrame
        {
            ImageFrame frame;
            quint64 completedCount{0};
        };

        HardwareRuntime* hardwareRuntime{nullptr};
        // The load of a configuration, which a halt ends as well
        HardwareRuntime::Run loadRun;
        RecordingManager* recordingManager{nullptr};
        ProcessingManager* processingManager{nullptr};
        std::unique_ptr<internal::ProcessingModuleRegistry> processingModuleRegistry;
        // Owned by the registry
        internal::PythonProcessingProvider* pythonProvider{nullptr};
        StageMosaicManager* stageMosaicManager{nullptr};
        SkillManager* skillManager{nullptr};
        internal::DaqDeviceManager* daqDeviceManager{nullptr};
        internal::SignalSourceManager* signalSourceManager{nullptr};
        struct ScanImageSessionState
        {
            std::shared_ptr<RecordingSessionData> session;
            QString baseName;
            quint64 lastTimestampNs{0};
        };
        QHash<QString, std::shared_ptr<internal::ScanImageAssembler>> scanImageAssemblers;
        QHash<QString, ScanImageSessionState> scanImageSessions;
        QHash<QString, ExperimentDocument> experiments;
        QHash<QString, std::shared_ptr<RecordingSessionData>> sessions;
        QString activeExperimentId;
        QStringList experimentStartedPreviewCameraIds;
        bool experimentCancelRequested{false};
        RecordingProgress recordingProgress;
        RecordingWriterStatus recordingWriterStatus;
        QString episodeDirectory;
        QMutex processedDeliveryMutex;
        QHash<QString, PendingProcessedFrame> pendingProcessedFrames;
        bool processedFlushQueued{false};
        // The hook points and the one event that waits at a point. Guarded by mutex, as the
        // acquisition thread waits while the GUI thread replies.
        struct HookState
        {
            QMutex mutex;
            QWaitCondition replied;
            bool beforeEvent{false};
            bool afterEvent{false};
            int timeoutMs{5000};
            quint64 nextId{0};
            // 0 when no event waits
            quint64 waitingId{0};
            std::optional<HookReply> reply;
        };
        HookState hooks;
    };

    // Return the compiled core version string
    QString ScopeOneCore::getVersion()
    {
        return QStringLiteral(SCOPEONE_CORE_VERSION_STRING);
    }

    // Return the unified device catalog owned by the hardware runtime
    QList<HardwareDeviceDescriptor> ScopeOneCore::hardwareDevices() const
    {
        return m_managers->hardwareRuntime->devices();
    }

    // Return the linked MMCore version
    QString ScopeOneCore::getMMCoreVersion()
    {
        return HardwareRuntime::microManagerVersion();
    }

    // Return the compiled OpenCV version
    QString ScopeOneCore::getOpenCVVersion()
    {
        return QStringLiteral(CV_VERSION);
    }

    // Return the ScopeWriter libtiff version
    QString ScopeOneCore::getScopeWriterVersion()
    {
        return QString::fromStdString(scopewriter::version());
    }

    QString ScopeOneCore::getLibTiffVersion()
    {
        return QString::fromStdString(scopewriter::libTiffVersion());
    }

    // Return the ScopeWriter zlib version
    QString ScopeOneCore::getZlibVersion()
    {
        return QString::fromStdString(scopewriter::zlibVersion());
    }

    // Build the graph layer key for one raw source
    QString ScopeOneCore::rawLayerKey(const QString& cameraId)
    {
        return QStringLiteral("raw:%1").arg(cameraId.trimmed());
    }

    // Build the graph layer key for one processed source
    QString ScopeOneCore::processedLayerKey(const QString& cameraId)
    {
        return QStringLiteral("proc:%1").arg(cameraId.trimmed());
    }

    // Build the graph layer key for one tool stream
    QString ScopeOneCore::toolLayerKey(const QString& sourceId)
    {
        return QStringLiteral("tool:%1").arg(sourceId.trimmed());
    }

    // Build the graph layer key for one static source
    QString ScopeOneCore::staticLayerKey(const QString& sourceId)
    {
        return QStringLiteral("static:%1").arg(sourceId.trimmed());
    }

    // Extract the source id encoded in a graph layer key
    QString ScopeOneCore::sourceIdFromLayerKey(const QString& layerKey)
    {
        const QString trimmedLayerKey = layerKey.trimmed();
        const int separator = trimmedLayerKey.indexOf(QLatin1Char(':'));
        return separator >= 0 ? trimmedLayerKey.mid(separator + 1) : trimmedLayerKey;
    }

    bool ScopeOneCore::isRawLayerKey(const QString& layerKey)
    {
        return layerKey.trimmed().startsWith(QStringLiteral("raw:"));
    }

    bool ScopeOneCore::isProcessedLayerKey(const QString& layerKey)
    {
        return layerKey.trimmed().startsWith(QStringLiteral("proc:"));
    }

    bool ScopeOneCore::isToolLayerKey(const QString& layerKey)
    {
        return layerKey.trimmed().startsWith(QStringLiteral("tool:"));
    }

    bool ScopeOneCore::isStaticLayerKey(const QString& layerKey)
    {
        return layerKey.trimmed().startsWith(QStringLiteral("static:"));
    }

    QString ScopeOneCore::triggerActionName(Trigger::Action action)
    {
        switch (action)
        {
        case Trigger::Action::Record:
            return QStringLiteral("record");
        case Trigger::Action::ApplyPreset:
            return QStringLiteral("apply_preset");
        case Trigger::Action::StopPreview:
            return QStringLiteral("stop_preview");
        }
        return {};
    }

    bool ScopeOneCore::triggerActionFromName(const QString& name, Trigger::Action& action)
    {
        for (Trigger::Action candidate : {Trigger::Action::Record, Trigger::Action::ApplyPreset,
                                          Trigger::Action::StopPreview})
        {
            if (triggerActionName(candidate) == name)
            {
                action = candidate;
                return true;
            }
        }
        return false;
    }

    QString ScopeOneCore::skillStateName(SkillState state)
    {
        switch (state)
        {
        case SkillState::Idle:
            return QStringLiteral("idle");
        case SkillState::Running:
            return QStringLiteral("running");
        case SkillState::Completed:
            return QStringLiteral("completed");
        case SkillState::Canceled:
            return QStringLiteral("canceled");
        case SkillState::Failed:
            return QStringLiteral("failed");
        }
        return QStringLiteral("failed");
    }

    QString ScopeOneCore::hookPointName(HookPoint point)
    {
        return point == HookPoint::BeforeEvent ? QStringLiteral("before_event") : QStringLiteral("after_event");
    }

    bool ScopeOneCore::hookPointFromName(const QString& name, HookPoint& point)
    {
        for (HookPoint candidate : {HookPoint::BeforeEvent, HookPoint::AfterEvent})
        {
            if (hookPointName(candidate) == name)
            {
                point = candidate;
                return true;
            }
        }
        return false;
    }

    void ScopeOneCore::ensureSceneLayer(const QString& layerKey,
                                        const QString& sourceId,
                                        const QString& name,
                                        DocumentLayerKind kind)
    {
        DocumentLayer layer;
        layer.id = layerKey.trimmed();
        layer.sourceId = sourceId.trimmed();
        layer.name = name.trimmed();
        layer.kind = kind;
        // A processed layer starts in the colormap of the raw layer of its camera
        DocumentLayer rawLayer;
        if (kind == DocumentLayerKind::Processed && m_imageSceneModel->findLayer(rawLayerKey(sourceId), rawLayer))
        {
            layer.display.colormap = rawLayer.display.colormap;
        }
        m_imageSceneModel->ensureLayer(layer);
    }

    // Wire core managers and public signals into one facade object
    ScopeOneCore::ScopeOneCore(QObject* parent)
        : QObject(parent)
          , m_managers(std::make_unique<Managers>())
    {
        if (!Log::directory().isEmpty())
        {
            m_actionFile = std::make_unique<QFile>(QDir(Log::directory()).filePath(QStringLiteral("actions.jsonl")));
            if (!m_actionFile->open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
            {
                qWarning().noquote() << QStringLiteral("Cannot write the action log %1: %2")
                                            .arg(QDir::toNativeSeparators(m_actionFile->fileName()),
                                                 m_actionFile->errorString());
                m_actionFile.reset();
            }
        }
        qRegisterMetaType<std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>>(
            "std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>");
        qRegisterMetaType<scopeone::core::ScopeOneCore::RecordingWriterStatus>(
            "scopeone::core::ScopeOneCore::RecordingWriterStatus");
        qRegisterMetaType<scopeone::core::ScopeOneCore::HistogramStats>(
            "scopeone::core::ScopeOneCore::HistogramStats");
        qRegisterMetaType<scopeone::core::ScopeOneCore::LoadConfigResult>(
            "scopeone::core::ScopeOneCore::LoadConfigResult");
        qRegisterMetaType<scopeone::core::ScopeOneCore::SkillStatus>(
            "scopeone::core::ScopeOneCore::SkillStatus");
        qRegisterMetaType<scopeone::core::ImageFrame>("scopeone::core::ImageFrame");
        qRegisterMetaType<scopeone::core::SignalSourceState>(
            "scopeone::core::SignalSourceState");
        qRegisterMetaType<scopeone::core::DaqState>("scopeone::core::DaqState");
        qRegisterMetaType<scopeone::core::DaqInputChunk>(
            "scopeone::core::DaqInputChunk");
        qRegisterMetaType<scopeone::core::TimeSeriesChunk>(
            "scopeone::core::TimeSeriesChunk");
        qRegisterMetaType<scopeone::core::TimestampedEventChunk>(
            "scopeone::core::TimestampedEventChunk");
        qRegisterMetaType<scopeone::core::ScanImageConfig>(
            "scopeone::core::ScanImageConfig");
        m_managers->processingModuleRegistry =
            std::make_unique<internal::ProcessingModuleRegistry>();
        auto pythonProvider = std::make_unique<internal::PythonProcessingProvider>();
        m_managers->pythonProvider = pythonProvider.get();
        m_managers->processingModuleRegistry->addProvider(std::move(pythonProvider));
        // The Python scripts the user added before. One that cannot be read now stays in the
        // settings, so a missing interpreter does not lose it.
        for (const QString& path : QSettings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"))
                                       .value(kPythonScriptsKey).toStringList())
        {
            QString error;
            const QList<internal::PythonScriptModule> modules = m_managers->pythonProvider->readScript(path, error);
            if (!error.isEmpty())
            {
                qWarning().noquote() << QStringLiteral("Failed to load Python script %1: %2").arg(path, error);
                continue;
            }
            m_managers->pythonProvider->setScript(path, modules);
        }
        m_histogramThreadPool = std::make_unique<QThreadPool>();
        m_histogramThreadPool->setMaxThreadCount(1);
        m_hardwareThreadPool = std::make_unique<QThreadPool>();
        m_hardwareThreadPool->setMaxThreadCount(1);
        m_snapThreadPool = std::make_unique<QThreadPool>();
        m_snapThreadPool->setMaxThreadCount(1);
        m_lightsOffThreadPool = std::make_unique<QThreadPool>();
        m_lightsOffThreadPool->setMaxThreadCount(1);
        m_sessionFrameThreadPool = std::make_unique<QThreadPool>();
        m_sessionFrameThreadPool->setMaxThreadCount(1);
        m_offlineProcessingThreadPool = std::make_unique<QThreadPool>();
        m_offlineProcessingThreadPool->setMaxThreadCount(1);
        m_previewFlushTimer = new QTimer(this);
        m_previewFlushTimer->setSingleShot(true);
        m_previewFlushTimer->setTimerType(Qt::PreciseTimer);
        connect(m_previewFlushTimer, &QTimer::timeout,
                this, &ScopeOneCore::flushPreviewFrames);
        m_layerFrameRateTimer = new QTimer(this);
        m_layerFrameRateTimer->setInterval(3000);
        connect(m_layerFrameRateTimer, &QTimer::timeout,
                this, &ScopeOneCore::updateLayerFrameRates);
        m_layerFrameRateElapsed.start();
        m_layerFrameRateTimer->start();
        m_imageSceneModel = new ImageSceneModel(this);
        connect(m_imageSceneModel, &ImageSceneModel::markupsChanged,
                this, &ScopeOneCore::syncLineProfileFromScene);
        m_imageWorkspace = new ImageWorkspace(this, this);
        m_managers->hardwareRuntime = new HardwareRuntime(this);
        m_managers->hardwareRuntime->setActionLogger(
            [this](const QString& operation, const QJsonObject& parameters, bool success, const QString& error)
            {
                logAction(QStringLiteral("core"), operation, parameters, success, error);
            });
        connect(m_managers->hardwareRuntime, &HardwareRuntime::devicesChanged,
                this, [this]()
                {
                    synchronizeCameraIdsFromRegistry();
                    emit hardwareDevicesChanged();
                });
        connect(m_managers->hardwareRuntime, &HardwareRuntime::previewStateChanged,
                this, &ScopeOneCore::previewStateChanged);
        m_settingsTimer = new QTimer(this);
        m_settingsTimer->setSingleShot(true);
        m_settingsTimer->setInterval(100);
        connect(m_settingsTimer, &QTimer::timeout, this, &ScopeOneCore::publishSettings);
        connect(m_managers->hardwareRuntime, &HardwareRuntime::propertyChanged, this, &ScopeOneCore::noteProperty);
        connect(this, &ScopeOneCore::previewStateChanged,
                this, &ScopeOneCore::zeroStoppedLayerFrameRates);
        m_managers->recordingManager = new RecordingManager(this);
        m_managers->signalSourceManager = m_managers->hardwareRuntime->signalSourceManager();
        m_managers->daqDeviceManager = m_managers->hardwareRuntime->daqDeviceManager();
        connect(m_managers->signalSourceManager, &internal::SignalSourceManager::sourcesChanged,
                this, &ScopeOneCore::signalSourcesChanged);
        connect(m_managers->daqDeviceManager, &internal::DaqDeviceManager::devicesChanged,
                this, &ScopeOneCore::daqDevicesChanged);
        m_managers->processingManager = new ProcessingManager(this);
        m_managers->stageMosaicManager = new StageMosaicManager(this, m_managers->hardwareRuntime, this);
        m_managers->skillManager = new SkillManager(this, m_managers->hardwareRuntime, this);
        m_managers->recordingWriterStatus.reset(
            m_managers->recordingManager->recordedMaxBytes());
        m_managers->recordingManager->setHardwareRuntime(m_managers->hardwareRuntime);
        m_managers->recordingManager->setLatestFrameFetcher(
            [this](const QString& cameraId, ImageFrame& frame)
            {
                frame = graphFrame(rawLayerKey(cameraId));
                return frame.isValid();
            });
        m_managers->recordingManager->setSessionPreparationCallback(
            [this](RecordingSessionData& session)
            {
                QList<DocumentLayer> layers;
                QList<DocumentMarkup> markups;
                filterRecordingPresentation(m_imageSceneModel->document(), layers, markups);
                session.setPresentationState(layers, markups);
                // The log since the configuration was loaded, so the settings that led to the
                // recording are in it too. It is counted by entries, not by the wall clock, which
                // can step back.
                QJsonArray actionLog;
                const QMutexLocker locker(&m_actionLogMutex);
                const quint64 firstCount = m_actionLogCount - static_cast<quint64>(m_actionLog.size());
                const qsizetype first = m_configLoadedLogCount > firstCount
                                            ? static_cast<qsizetype>(m_configLoadedLogCount - firstCount)
                                            : 0;
                for (qsizetype index = first; index < m_actionLog.size(); ++index)
                {
                    actionLog.append(actionLogEntryToJson(m_actionLog.at(index)));
                }
                session.setActionLog(actionLog);
            });

        connect(m_managers->signalSourceManager,
                &internal::SignalSourceManager::timeSeriesReady,
                this,
                &ScopeOneCore::handleSignalTimeSeries);
        connect(m_managers->signalSourceManager,
                &internal::SignalSourceManager::timestampedEventsReady,
                this,
                &ScopeOneCore::handleTimestampedSignalEvents);
        connect(m_managers->signalSourceManager,
                &internal::SignalSourceManager::sourceStateChanged,
                this,
                [this](const QString& sourceId,
                       SignalSourceState state,
                       const QString& message)
                {
                    if (state == SignalSourceState::Idle
                        || state == SignalSourceState::Error)
                    {
                        finishScanImageSession(
                            sourceId,
                            state == SignalSourceState::Error
                                ? ExperimentRunState::Failed
                                : ExperimentRunState::Completed,
                            message);
                    }
                    emit signalSourceStateChanged(sourceId, state, message);
                });
        connect(m_managers->signalSourceManager,
                &internal::SignalSourceManager::sourceError,
                this,
                &ScopeOneCore::signalSourceError);
        connect(m_managers->daqDeviceManager,
                &internal::DaqDeviceManager::stateChanged,
                this,
                &ScopeOneCore::daqStateChanged);
        connect(m_managers->daqDeviceManager,
                &internal::DaqDeviceManager::deviceError,
                this,
                &ScopeOneCore::daqError);
        connect(m_managers->daqDeviceManager,
                &internal::DaqDeviceManager::inputDataReady,
                this,
                &ScopeOneCore::daqInputDataReady);

        // Queued, as a camera stops its preview for a moment to change a setting
        connect(m_managers->hardwareRuntime, &HardwareRuntime::previewStateChanged,
                this, &ScopeOneCore::failSnapsWithoutPreview, Qt::QueuedConnection);

        internal::CameraFrameDelivery* const frameDelivery = m_managers->hardwareRuntime->frameDelivery();
        connect(m_managers->hardwareRuntime, &HardwareRuntime::frameReady,
                this, &ScopeOneCore::handleIncomingRawFrame);
        // Keeps processing input on the thread that delivered the frame
        connect(frameDelivery, &internal::CameraFrameDelivery::processingFrameReady,
                this, &ScopeOneCore::submitProcessingFrame,
                Qt::DirectConnection);
        connect(frameDelivery, &internal::CameraFrameDelivery::framesAcquired,
                this, [this](const QString& cameraId, quint64 frameCount)
                {
                    addLightExposure(cameraId, frameCount);
                    recordLayerFrame(rawLayerKey(cameraId), frameCount);
                    emit rawFramesAcquired(cameraId, frameCount);
                });
        connect(frameDelivery, &internal::CameraFrameDelivery::recordingFramesReady,
                m_managers->recordingManager, &RecordingManager::onRawFramesReady);
        connect(frameDelivery, &internal::CameraFrameDelivery::deliveryFailed,
                m_managers->recordingManager, &RecordingManager::onFrameDeliveryFailed);

        // The frames of an experiment come past framesAcquired, and a multi-position experiment lit the
        // sample without counting against the light budget. The camera had often moved on to the
        // exposure of the next channel when the frame came, so the exposure is that of the event.
        connect(m_managers->recordingManager, &RecordingManager::mdaFrameExposed,
                this, [this](const QString& cameraId, double exposureMs) { addLightExposure(cameraId, 1, exposureMs); });
        connect(m_managers->recordingManager, &RecordingManager::mdaRawFrameReady,
                this, [this](const ImageFrame& frame)
                {
                    handleIncomingRawFrame(frame);
                    recordLayerFrame(rawLayerKey(frame.cameraId));
                    submitProcessingFrame(frame);
                },
                Qt::QueuedConnection);

        connect(m_managers->recordingManager, &RecordingManager::progressChanged,
                this,
                [this](int phase,
                       qint64 frameCurrent,
                       qint64 frameTarget,
                       int burstCurrent,
                       int burstTarget,
                       qint64 waitRemainingMs,
                       int timeIndex,
                       int timeCount,
                       int zIndex,
                       int zCount,
                       int positionIndex,
                       int positionCount,
                       bool hasXY,
                       double x,
                       double y,
                       bool hasZ,
                       double z)
                {
                    RecordingProgress& progress = m_managers->recordingProgress;
                    progress.phase = phase;
                    progress.frameCurrent = frameCurrent;
                    progress.frameTarget = frameTarget;
                    progress.burstCurrent = burstCurrent;
                    progress.burstTarget = burstTarget;
                    progress.waitRemainingMs = waitRemainingMs;
                    progress.timeIndex = timeIndex;
                    progress.timeCount = timeCount;
                    progress.zIndex = zIndex;
                    progress.zCount = zCount;
                    progress.positionIndex = positionIndex;
                    progress.positionCount = positionCount;
                    progress.hasXY = hasXY;
                    progress.x = x;
                    progress.y = y;
                    progress.hasZ = hasZ;
                    progress.z = z;
                    emit recordingProgressChanged(phase,
                                                  frameCurrent,
                                                  frameTarget,
                                                  burstCurrent,
                                                  burstTarget,
                                                  waitRemainingMs,
                                                  timeIndex,
                                                  timeCount,
                                                  zIndex,
                                                  zCount,
                                                  positionIndex,
                                                  positionCount,
                                                  hasXY,
                                                  x,
                                                  y,
                                                  hasZ,
                                                  z);
                });
        connect(m_managers->recordingManager, &RecordingManager::writerStatusChanged,
                this, [this](const RecordingWriterStatus& status)
                {
                    m_managers->recordingWriterStatus = status;
                    emit recordingWriterStatusChanged(status);
                });
        connect(m_managers->recordingManager, &RecordingManager::recordingStateChanged,
                this, &ScopeOneCore::recordingStateChanged);
        connect(m_managers->recordingManager, &RecordingManager::timePointFinished,
                this, &ScopeOneCore::timePointFinished);
        connect(m_managers->recordingManager, &RecordingManager::recordingStopped,
                this, [this](const std::shared_ptr<RecordingSessionData>& session)
                {
                    finalizeActiveExperiment(session);
                    emit recordingStopped(session);
                });
        connect(m_managers->stageMosaicManager, &StageMosaicManager::progressChanged,
                this, &ScopeOneCore::stageMosaicProgress);
        connect(m_managers->stageMosaicManager, &StageMosaicManager::frameUpdated,
                this, &ScopeOneCore::stageMosaicFrameUpdated);
        connect(m_managers->stageMosaicManager, &StageMosaicManager::finished,
                this, &ScopeOneCore::stageMosaicFinished);
        connect(m_managers->skillManager, &SkillManager::finished,
                this, &ScopeOneCore::skillFinished);

        connect(m_managers->processingManager, &ProcessingManager::imageProcessed,
                this, &ScopeOneCore::handleProcessedFrame,
                Qt::DirectConnection);
        connect(m_managers->processingManager, &ProcessingManager::processingFrameFinished,
                m_managers->hardwareRuntime, &HardwareRuntime::finishProcessingFrame,
                Qt::DirectConnection);
        connect(m_managers->processingManager, &ProcessingManager::processingError,
                this, [this](const QString& errorMessage)
                {
                    // Logged once until another error comes or the processing starts again, as a
                    // module may fail on every frame
                    if (errorMessage != m_lastProcessingError)
                    {
                        m_lastProcessingError = errorMessage;
                        qWarning().noquote() << QStringLiteral("Processing error: %1").arg(errorMessage);
                    }
                    emit processingError(errorMessage);
                });
        connect(m_managers->processingManager, &ProcessingManager::measurementsReady,
                this, &ScopeOneCore::handleMeasurements, Qt::QueuedConnection);

        // The stored settings that change how the core records and finds device adapters, the
        // same with or without a window
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        setRecordingMaxPendingWriteBytes(
            settings.value(QStringLiteral("Recording/MaxPendingWriteBytes"), recordingMaxPendingWriteBytes())
                .toLongLong());
        const QString adapterDirectoryKey = QStringLiteral("Hardware/MicroManagerDirectory");
        const QString adapterDirectory = settings.contains(adapterDirectoryKey)
                                             ? settings.value(adapterDirectoryKey).toString().trimmed()
                                             : detectedMicroManagerDirectory();
        if (!setAdditionalDeviceAdapterSearchPaths(
                adapterDirectory.isEmpty() ? QStringList{} : QStringList{adapterDirectory}))
        {
            qWarning().noquote() << QStringLiteral("Ignoring invalid Micro-Manager directory: %1")
                                    .arg(adapterDirectory);
        }
    }

    // Release loaded devices before the facade is destroyed
    ScopeOneCore::~ScopeOneCore()
    {
        // The skill thread posts its Core calls to this object, so it ends before anything goes away
        m_managers->skillManager->shutdown();
        m_hardwareThreadPool->waitForDone();
        m_snapThreadPool->waitForDone();
        m_lightsOffThreadPool->waitForDone();
        m_sessionFrameThreadPool->waitForDone();
        for (const auto& token : std::as_const(m_processingRequestCancelTokens))
        {
            token->store(true);
        }
        m_offlineProcessingThreadPool->waitForDone();
        m_managers->recordingManager->shutdown();
        m_pendingStageCommands = 0;
        m_configurationOperationRunning = false;
        unloadConfigurationForShutdown();
        m_histogramThreadPool->waitForDone();
        delete m_managers->processingManager;
        m_managers->processingManager = nullptr;
    }

    // Return the public configuration lifecycle state
    QString ScopeOneCore::configurationState() const
    {
        switch (m_configurationState)
        {
        case ConfigurationState::Unloaded:
            return QStringLiteral("unloaded");
        case ConfigurationState::Loading:
            return QStringLiteral("loading");
        case ConfigurationState::Loaded:
            return QStringLiteral("loaded");
        case ConfigurationState::PartiallyLoaded:
            return QStringLiteral("partially_loaded");
        case ConfigurationState::Unloading:
            return QStringLiteral("unloading");
        case ConfigurationState::Failed:
            return QStringLiteral("failed");
        }
        return QStringLiteral("failed");
    }

    // Collect camera ids that currently have active previews
    QStringList ScopeOneCore::runningPreviewCameraIds() const
    {
        QStringList running;
        for (const QString& cameraId : m_cameraIds)
        {
            if (m_managers->hardwareRuntime->isPreviewRunning(cameraId))
            {
                running.append(cameraId);
            }
        }
        return running;
    }

    // Return the effective scale for one camera
    double ScopeOneCore::cameraPixelSizeUm(const QString& cameraId) const
    {
        return m_managers->hardwareRuntime->pixelSizeUm(cameraId);
    }

    QString ScopeOneCore::cameraPixelSizePreset(const QString& cameraId) const
    {
        const auto preset = m_managers->hardwareRuntime->pixelSizePreset(cameraId);
        return preset ? preset->name : QString{};
    }

    // The scales of the cameras that have one
    QHash<QString, double> ScopeOneCore::cameraPixelSizesUm(const QStringList& cameraIds) const
    {
        QHash<QString, double> pixelSizesUm;
        for (const QString& cameraId : cameraIds)
        {
            const double pixelSizeUm = cameraPixelSizeUm(cameraId);
            if (pixelSizeUm > 0.0)
            {
                pixelSizesUm.insert(cameraId, pixelSizeUm);
            }
        }
        return pixelSizesUm;
    }

    QHash<QString, CameraSettings> ScopeOneCore::cameraSettings(const QStringList& cameraIds,
                                                               const QJsonObject& deviceProperties) const
    {
        QHash<QString, CameraSettings> settings;
        for (const QString& cameraId : cameraIds)
        {
            const QString camera = cameraId.trimmed();
            settings.insert(camera, m_managers->hardwareRuntime->cameraSettings(
                                        camera, deviceProperties.value(camera).toObject()));
        }
        return settings;
    }

    bool ScopeOneCore::setCameraPixelSize(const QString& cameraId, double pixelSizeUm,
                                          const std::optional<std::array<double, 4>>& affine,
                                          const QString& group, const QString& name, QString* errorMessage)
    {
        const QString camera = cameraId.trimmed();
        QJsonObject parameters{{QStringLiteral("camera"), camera}, {QStringLiteral("pixelSizeUm"), pixelSizeUm}};
        if (affine)
        {
            parameters.insert(QStringLiteral("affine"), QJsonArray{(*affine)[0], (*affine)[1], (*affine)[2], (*affine)[3]});
        }
        if (!group.isEmpty())
        {
            parameters.insert(QStringLiteral("group"), group);
        }
        if (!name.isEmpty())
        {
            parameters.insert(QStringLiteral("preset"), name);
        }
        QString error;
        bool ok = false;
        {
            ActionRecord action(this, QStringLiteral("set_camera_pixel_size"), parameters, &error);
            if (!m_cameraIds.contains(camera) || !std::isfinite(pixelSizeUm) || pixelSizeUm < 0.0
                || (affine && !std::all_of(affine->begin(), affine->end(), [](double v) { return std::isfinite(v); })))
            {
                error = QStringLiteral("Unknown camera, or a pixel size or transform that is not a finite number");
            }
            else
            {
                ok = action.done(m_managers->hardwareRuntime->setPixelSize(camera, pixelSizeUm, affine, group, name, &error));
            }
        }
        if (errorMessage) *errorMessage = error;
        publishPixelSizes();
        return ok;
    }

    std::optional<std::array<double, 4>> ScopeOneCore::cameraStageAffine(const QString& cameraId) const
    {
        const auto affine = m_managers->hardwareRuntime->pixelSizeAffine(cameraId);
        if (!affine)
        {
            return std::nullopt;
        }
        return std::array<double, 4>{(*affine)[0], (*affine)[1], (*affine)[3], (*affine)[4]};
    }

    // Return external device adapter directories searched after the application directory
    QStringList ScopeOneCore::additionalDeviceAdapterSearchPaths() const
    {
        return m_managers->hardwareRuntime->deviceAdapterSearchPaths();
    }

    // Set external device adapter directories for subsequent configuration loads
    bool ScopeOneCore::setAdditionalDeviceAdapterSearchPaths(const QStringList& paths)
    {
        if (m_configurationOperationRunning)
        {
            return false;
        }
        QStringList normalizedPaths;
        for (const QString& path : paths)
        {
            const QFileInfo directory(path.trimmed());
            if (!directory.isDir())
            {
                return false;
            }
            const QString normalizedPath = QDir::cleanPath(directory.absoluteFilePath());
            if (!normalizedPaths.contains(normalizedPath, Qt::CaseInsensitive))
            {
                normalizedPaths.append(normalizedPath);
            }
        }
        m_managers->hardwareRuntime->setDeviceAdapterSearchPaths(normalizedPaths);
        return true;
    }

    // Applies a completed device load to the public state
    void ScopeOneCore::applyLoadedConfiguration(const QString& configPath,
                                                const LoadConfigResult& result)
    {
        m_configurationFailedDevices = result.failedDevices;
        m_configurationError.clear();
        m_configurationState = result.failedDevices.isEmpty()
                                  ? ConfigurationState::Loaded
                                  : ConfigurationState::PartiallyLoaded;
        const QFileInfo configFile(configPath);
        m_loadedConfigPath = configPath.trimmed().isEmpty()
                                 ? QString()
                                 : configFile.absoluteFilePath();
        m_loadedConfigSha256.clear();
        QFile file(m_loadedConfigPath);
        if (file.open(QIODevice::ReadOnly))
        {
            m_loadedConfigSha256 = QString::fromLatin1(
                QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex());
        }
        const QMutexLocker locker(&m_actionLogMutex);
        m_configLoadedLogCount = m_actionLogCount;
    }

    void ScopeOneCore::synchronizeCameraIdsFromRegistry()
    {
        QStringList nextCameraIds;
        for (const HardwareDeviceDescriptor& device
             : m_managers->hardwareRuntime->devices())
        {
            const QString logicalId = device.deviceId.trimmed();
            if (device.kind == HardwareDeviceKind::Camera
                && !logicalId.isEmpty()
                && !nextCameraIds.contains(logicalId))
            {
                nextCameraIds.append(logicalId);
            }
        }
        nextCameraIds.sort(Qt::CaseInsensitive);

        for (const QString& cameraId : m_cameraIds)
        {
            if (!nextCameraIds.contains(cameraId))
            {
                clearLiveFrames(cameraId);
                m_imageSceneModel->removeLayer(rawLayerKey(cameraId));
                m_imageSceneModel->removeLayer(processedLayerKey(cameraId));
            }
        }
        m_cameraIds = nextCameraIds;
        if (!m_realTimeProcessingSource.isEmpty()
            && !m_cameraIds.contains(m_realTimeProcessingSource))
        {
            m_realTimeProcessingSource.clear();
            emit processingSettingsChanged();
        }
        for (const QString& cameraId : m_cameraIds)
        {
            ensureSceneLayer(rawLayerKey(cameraId),
                             cameraId,
                             QStringLiteral("%1 Raw").arg(cameraId),
                             DocumentLayerKind::Raw);
            ensureSceneLayer(processedLayerKey(cameraId),
                             cameraId,
                             QStringLiteral("%1 Processed").arg(cameraId),
                             DocumentLayerKind::Processed);
        }
    }

    // What a finished load brought up, in the log
    void ScopeOneCore::logConfigurationLoaded(const LoadConfigResult& result) const
    {
        if (result.successCount > 0)
        {
            qInfo().noquote() << QStringLiteral("%1 device(s) initialized").arg(result.successCount);
        }
        if (result.failCount > 0)
        {
            qWarning().noquote() << QStringLiteral("%1 device(s) failed to initialize: %2")
                                        .arg(result.failCount)
                                        .arg(result.failedDevices.join(QStringLiteral(", ")));
        }
        if (result.skippedCameraCount > 0)
        {
            qInfo().noquote() << QStringLiteral("%1 camera(s) run in their own process").arg(result.skippedCameraCount);
        }
        if (!result.cameraIds.isEmpty())
        {
            qInfo().noquote() << QStringLiteral("%1 camera(s) ready").arg(result.cameraIds.size());
        }
        else if (result.foundCamera)
        {
            qWarning().noquote() << QStringLiteral("No cameras were initialized");
        }
        else
        {
            qWarning().noquote() << QStringLiteral("No camera devices in configuration");
        }
        qInfo().noquote() << QStringLiteral("Configuration loaded (%1): %2")
                                 .arg(configurationState(), loadedConfigurationPath());
    }

    // Complete a failed configuration load and publish one consistent result
    void ScopeOneCore::finishConfigurationLoadFailure(const LoadConfigResult& result,
                                                      const QString& errorMessage)
    {
        logDeviceLoad(result, false, errorMessage.isEmpty() ? QStringLiteral("Failed to load configuration") : errorMessage);
        m_managers->hardwareRuntime->setConfigurationPath({});
        m_configurationState = ConfigurationState::Failed;
        m_configurationError = errorMessage.isEmpty()
                                   ? QStringLiteral("Failed to load configuration")
                                   : errorMessage;
        m_configurationFailedDevices = result.failedDevices;
        m_configurationOperationRunning = false;
        qCritical().noquote() << QStringLiteral("Configuration failed: %1").arg(m_configurationError);
        finishConfigurationAction(false, m_configurationError);
        emit hardwareConfigurationChanged();
        emit configurationLoadFinished(false, result, m_configurationError);
    }

    // Whoever asked for the load logs the request, and Core logs what it loaded, so the log tells which
    // devices ran also after the cfg file changed
    void ScopeOneCore::logDeviceLoad(const LoadConfigResult& result, bool success, const QString& error)
    {
        QJsonArray devices;
        // The result lists the Micro-Manager devices only, and the devices of ScopeOne drivers were missing
        for (const HardwareDeviceDescriptor& device : m_managers->hardwareRuntime->devices())
        {
            devices.append(QJsonObject{{QStringLiteral("device"), device.deviceId},
                                       {QStringLiteral("driver"), device.providerId},
                                       {QStringLiteral("name"), device.name}});
        }
        logAction(QStringLiteral("core"), QStringLiteral("load_devices"),
                  {{QStringLiteral("configPath"), m_managers->hardwareRuntime->configurationPath()},
                   {QStringLiteral("snapshot"), m_configurationSnapshot},
                   {QStringLiteral("devices"), devices},
                   {QStringLiteral("failedDevices"), QJsonArray::fromStringList(result.failedDevices)}},
                  success, error);
    }

    // Logs a load or unload that the app started, when it finishes
    void ScopeOneCore::finishConfigurationAction(bool success, const QString& error)
    {
        if (!m_configurationAction.isEmpty())
        {
            recordAction(m_configurationAction, m_configurationActionParameters, success, error);
            m_configurationAction.clear();
        }
    }

    // Releases hardware synchronously during facade destruction
    void ScopeOneCore::unloadConfigurationForShutdown()
    {
        m_managers->hardwareRuntime->stopAllPreviews();
        m_managers->hardwareRuntime->applyShutdownSettings();
        clearConfigurationRuntime(false, true);
        m_managers->hardwareRuntime->unloadDevices();
        m_managers->hardwareRuntime->clear();
    }

    // Stops camera runtime and clears state owned by the facade thread
    void ScopeOneCore::clearConfigurationRuntime(bool notify, bool stopCameras)
    {
        m_managers->stageMosaicManager->cancel();
        m_managers->skillManager->cancel();
        const bool processingWasEnabled = isRealTimeProcessingEnabled();
        m_managers->processingManager->enableRealTimeProcessing(false);
        const QStringList cameraIds = m_cameraIds;
        m_managers->hardwareRuntime->stopAllPreviews();
        if (stopCameras)
        {
            m_managers->hardwareRuntime->takeDriverHosts();
        }

        for (const QString& cameraId : cameraIds)
        {
            clearLiveFrames(cameraId);
        }
        clearProcessedFrames();
        clearStaticFrames();
        m_cameraIds.clear();
        // The triggers name cameras and presets of this configuration; kept, they fired for a
        // camera of the next one that reused the id
        m_triggers.clear();
        ++m_triggerGeneration;
        m_triggerFiredMs.clear();
        m_managers->hardwareRuntime->setPreTriggerFrames({}, {});
        m_preTriggerFrameCounts.clear();
        m_preTriggerByteLimits.clear();
        m_loadedConfigPath.clear();
        m_managers->hardwareRuntime->setConfigurationPath({});
        m_loadedConfigSha256.clear();
        m_frameGraph.clear();
        m_previewFlushTimer->stop();
        m_previewPublishTimer.invalidate();
        m_histogramJobStates.clear();
        m_latestHistogramStats.clear();
        m_activeHistogramLayerKey.clear();
        m_imageSceneModel->reset();
        m_managers->hardwareRuntime->clearLoadedDevices();
        if (notify && processingWasEnabled)
        {
            emit processingSettingsChanged();
        }
        if (notify)
        {
            emit hardwareConfigurationChanged();
        }
    }

    // Reports in the configuration error why devices cannot be loaded or unloaded now
    bool ScopeOneCore::canStartConfigurationOperation()
    {
        if (m_configurationOperationRunning)
        {
            m_configurationError = QStringLiteral("Another configuration operation is running");
            return false;
        }
        if (m_pendingStageCommands > 0)
        {
            m_configurationError = QStringLiteral("A stage command is running");
            return false;
        }
        // A snap went on with its camera while the configuration was unloaded
        if (m_snapThreadPool->activeThreadCount() > 0 || m_lightsOffThreadPool->activeThreadCount() > 0)
        {
            m_configurationError = QStringLiteral("A snap or a halt is using the devices");
            return false;
        }
        if (isRecording() || m_managers->recordingManager->isFinalizing())
        {
            m_configurationError = QStringLiteral("Recording is still active or finalizing");
            return false;
        }
        return true;
    }

    // Loads a configuration on the serialized hardware worker
    bool ScopeOneCore::loadConfiguration(const QString& configPath)
    {
        const QString path = configPath.trimmed();
        const bool record = !ActionScope::active();
        const ActionScope scope;
        const QJsonObject parameters{{QStringLiteral("configPath"), path}};
        const auto refuse = [&](const QString& error)
        {
            m_configurationError = error;
            if (record) recordAction(QStringLiteral("load_config"), parameters, false, error);
            return false;
        };
        if (path.isEmpty())
        {
            return refuse(QStringLiteral("Configuration path is empty"));
        }
        if (!QFileInfo(path).isFile())
        {
            return refuse(QStringLiteral("Configuration file does not exist: %1").arg(path));
        }
        if (!canStartConfigurationOperation())
        {
            return refuse(m_configurationError);
        }
        if (record)
        {
            m_configurationAction = QStringLiteral("load_config");
            m_configurationActionParameters = parameters;
        }
        qInfo().noquote() << QStringLiteral("Loading configuration: %1").arg(path);
        // The cfg as it was loaded, as the file named in the log could be edited later and no longer
        // tell what ran
        m_configurationSnapshot.clear();
        if (!Log::directory().isEmpty())
        {
            const QString snapshot = QDateTime::currentDateTime().toString(QStringLiteral("HHmmss")) + QStringLiteral(".cfg");
            QFile::remove(QDir(Log::directory()).filePath(snapshot));
            if (QFile::copy(path, QDir(Log::directory()).filePath(snapshot)))
            {
                m_configurationSnapshot = snapshot;
            }
        }

        m_configurationError.clear();
        m_configurationFailedDevices.clear();
        m_configurationState = ConfigurationState::Loading;
        m_configurationOperationRunning = true;
        clearConfigurationRuntime(true, false);
        m_managers->loadRun = m_managers->hardwareRuntime->newRun({});
        stopDriverHosts([this, path]() { startConfigurationLoadTask(path); }, true);
        return true;
    }

    // Starts the loading of the devices after the teardown of the DriverHosts
    void ScopeOneCore::startConfigurationLoadTask(const QString& path)
    {
        auto* watcher = new QFutureWatcher<ConfigurationTaskResult>(this);
        connect(watcher, &QFutureWatcher<ConfigurationTaskResult>::finished,
                this, [this, watcher, path]()
        {
            ConfigurationTaskResult task = watcher->result();
            LoadConfigResult result;
            if (task.success)
            {
                const QStringList failedCameras = task.loadResult.failedCameras;
                result = toFacadeLoadConfigResult(task.loadResult);
                if (!failedCameras.isEmpty())
                {
                    const QString errorMessage = QStringLiteral("Failed to start the cameras: %1")
                                                     .arg(failedCameras.join(QStringLiteral(", ")));
                    startConfigurationLoadCleanupTask(result, errorMessage);
                    watcher->deleteLater();
                    return;
                }
                if (!m_managers->hardwareRuntime->registerLoadedDevices())
                {
                    const QString errorMessage =
                        QStringLiteral("Device catalog conflicts with registered hardware");
                    startConfigurationLoadCleanupTask(result, errorMessage);
                    watcher->deleteLater();
                    return;
                }
                applyLoadedConfiguration(path, result);
                for (const HardwareDeviceDescriptor& device : m_managers->hardwareRuntime->devices())
                {
                    if (device.kind == HardwareDeviceKind::Camera
                        && !result.cameraIds.contains(device.deviceId))
                    {
                        result.cameraIds.append(device.deviceId);
                    }
                }
                // The startup settings of the ScopeOne devices go over the DriverHosts, which the
                // hardware thread sets while the load stays unfinished
                auto* startup = new QFutureWatcher<void>(this);
                connect(startup, &QFutureWatcher<void>::finished, this, [this, startup, result]()
                {
                    startup->deleteLater();
                    m_configurationOperationRunning = false;
                    // A halt during the load found no devices to switch, and the light that the
                    // startup settings turned on stayed on
                    if (m_managers->hardwareRuntime->halted(m_managers->loadRun))
                    {
                        haltDevices();
                    }
                    m_managers->hardwareRuntime->setLightExposureS(0.0);
                    logConfigurationLoaded(result);
                    logDeviceLoad(result, true, {});
                    finishConfigurationAction(true, {});
                    readSettings();
                    emit hardwareConfigurationChanged();
                    emit configurationLoadFinished(true, result, {});
                });
                HardwareRuntime* const runtime = m_managers->hardwareRuntime;
                startup->setFuture(QtConcurrent::run(m_hardwareThreadPool.get(),
                                                     [runtime, run = m_managers->loadRun]()
                                                     {
                                                         const HardwareRuntime::RunContext runContext(run);
                                                         runtime->applyStartupSettings();
                                                     }));
            }
            else
            {
                result = toFacadeLoadConfigResult(task.loadResult);
                finishConfigurationLoadFailure(result, task.errorMessage);
            }
            watcher->deleteLater();
        });

        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        runtime->setConfigurationPath(QFileInfo(path).absoluteFilePath());
        const auto future = QtConcurrent::run(m_hardwareThreadPool.get(), [runtime, path]()
        {
            // The DriverHosts of the cameras take seconds to start, which the GUI thread does not wait for
            ConfigurationTaskResult task;
            task.success = runtime->loadConfiguration(path, task.loadResult, task.errorMessage);
            return task;
        });
        watcher->setFuture(future);
    }

    // Stops the DriverHosts away from the GUI thread. With applyShutdown, the shutdown settings of
    // the cfg are applied first, as the hosts are taken only after them.
    void ScopeOneCore::stopDriverHosts(std::function<void()> next, bool applyShutdown)
    {
        auto stop = [this, next = std::move(next)]()
        {
            auto* watcher = new QFutureWatcher<void>(this);
            connect(watcher, &QFutureWatcher<void>::finished, this, [watcher, next]()
            {
                watcher->deleteLater();
                next();
            });
            watcher->setFuture(QtConcurrent::run(m_hardwareThreadPool.get(),
                                                 [hosts = m_managers->hardwareRuntime->takeDriverHosts()]() mutable
                                                 {
                                                     hosts.clear();
                                                 }));
        };
        if (!applyShutdown)
        {
            stop();
            return;
        }
        auto* shutdown = new QFutureWatcher<void>(this);
        connect(shutdown, &QFutureWatcher<void>::finished, this, [shutdown, stop]()
        {
            shutdown->deleteLater();
            stop();
        });
        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        shutdown->setFuture(QtConcurrent::run(m_hardwareThreadPool.get(),
                                              [runtime]() { runtime->applyShutdownSettings(); }));
    }

    // Stops the cameras and removes the devices after a failed configuration load
    void ScopeOneCore::startConfigurationLoadCleanupTask(const LoadConfigResult& result,
                                                         const QString& errorMessage)
    {
        stopDriverHosts([this, result, errorMessage]()
        {
            startDeviceUnloadAfterFailedLoad(result, errorMessage);
        });
    }

    // Removes the devices of a configuration that failed to load
    void ScopeOneCore::startDeviceUnloadAfterFailedLoad(const LoadConfigResult& result,
                                                        const QString& errorMessage)
    {
        auto* watcher = new QFutureWatcher<StageTaskResult>(this);
        connect(watcher, &QFutureWatcher<StageTaskResult>::finished,
                this, [this, watcher, result, errorMessage]()
        {
            const StageTaskResult task = watcher->result();
            finishConfigurationLoadFailure(
                result,
                task.errorMessage.isEmpty()
                    ? errorMessage
                    : QStringLiteral("%1; cleanup failed: %2")
                          .arg(errorMessage, task.errorMessage));
            watcher->deleteLater();
        });

        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        watcher->setFuture(QtConcurrent::run(m_hardwareThreadPool.get(), [runtime]()
        {
            StageTaskResult task;
            runtime->unloadDevices(&task.errorMessage);
            return task;
        }));
    }

    // Unloads devices on the serialized hardware worker
    bool ScopeOneCore::unloadConfiguration()
    {
        const bool record = !ActionScope::active();
        const ActionScope scope;
        if (!canStartConfigurationOperation())
        {
            if (record) recordAction(QStringLiteral("unload_config"), {}, false, m_configurationError);
            return false;
        }
        if (record)
        {
            m_configurationAction = QStringLiteral("unload_config");
            m_configurationActionParameters = {};
        }

        m_configurationError.clear();
        m_configurationFailedDevices.clear();
        m_configurationState = ConfigurationState::Unloading;
        m_configurationOperationRunning = true;
        clearConfigurationRuntime(true, false);
        stopDriverHosts([this]() { startConfigurationUnloadTask(); }, true);
        return true;
    }

    // Starts the unloading of the devices after camera teardown
    void ScopeOneCore::startConfigurationUnloadTask()
    {
        auto* watcher = new QFutureWatcher<StageTaskResult>(this);
        connect(watcher, &QFutureWatcher<StageTaskResult>::finished,
                this, [this, watcher]()
        {
            const StageTaskResult task = watcher->result();
            m_configurationState = task.success
                                       ? ConfigurationState::Unloaded
                                       : ConfigurationState::Failed;
            m_configurationError = task.success
                                       ? QString()
                                       : (task.errorMessage.isEmpty()
                                              ? QStringLiteral("Failed to unload configuration")
                                              : task.errorMessage);
            if (task.success)
            {
                m_configurationFailedDevices.clear();
            }
            m_configurationOperationRunning = false;
            if (task.success)
            {
                qInfo().noquote() << QStringLiteral("Configuration unloaded");
            }
            else
            {
                qCritical().noquote() << QStringLiteral("Configuration unload failed: %1").arg(m_configurationError);
            }
            finishConfigurationAction(task.success, m_configurationError);
            emit hardwareConfigurationChanged();
            emit configurationUnloadFinished(task.success, m_configurationError);
            watcher->deleteLater();
        });

        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        watcher->setFuture(QtConcurrent::run(m_hardwareThreadPool.get(), [runtime]()
        {
            StageTaskResult task;
            task.success = runtime->unloadDevices(&task.errorMessage);
            return task;
        }));
    }

    // Start preview for one camera or the full camera set
    bool ScopeOneCore::startPreview(const QString& cameraIdOrAll)
    {
        // Route preview to one camera or all cameras
        const QString target = cameraIdOrAll.trimmed();
        ActionRecord action(this, QStringLiteral("start_preview"), {{QStringLiteral("camera"), target}});
        if (m_configurationOperationRunning || target.isEmpty())
        {
            return false;
        }
        const bool started = m_managers->hardwareRuntime->startPreview(target);
        if (started)
        {
            emit previewStateChanged(true);
        }
        return action.done(started);
    }

    // Stop preview for one camera or the full camera set
    bool ScopeOneCore::stopPreview(const QString& cameraIdOrAll, QString* errorMessage)
    {
        const QString target = cameraIdOrAll.trimmed();
        ActionRecord action(this, QStringLiteral("stop_preview"), {{QStringLiteral("camera"), target}}, errorMessage);
        if (m_configurationOperationRunning || target.isEmpty())
        {
            return false;
        }
        // Changing the control target stops the previews of the other cameras, running or not, which
        // logged a stop for every idle camera
        const QStringList running = runningPreviewCameraIds();
        if (target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0 ? running.isEmpty() : !running.contains(target))
        {
            action.skip();
        }
        // A recording waits for the live frames of its cameras, so they keep running until it stops
        const QStringList recording = m_managers->recordingManager->liveRecordingCameraIds();
        if (!recording.isEmpty()
            && (target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0 || recording.contains(target)))
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("A recording is taking the frames of %1; stop the recording first")
                                    .arg(recording.join(QStringLiteral(", ")));
            }
            return false;
        }
        const bool stopped = m_managers->hardwareRuntime->stopPreview(target);
        if (stopped)
        {
            emit previewStateChanged(!runningPreviewCameraIds().isEmpty());
        }
        return action.done(stopped);
    }

    // Submit exposure changes through the active camera manager
    bool ScopeOneCore::setExposure(const QString& cameraIdOrAll, double exposureMs, QString* errorMessage)
    {
        const QString target = cameraIdOrAll.trimmed();
        ActionRecord action(this, QStringLiteral("set_exposure"),
                            {{QStringLiteral("camera"), target}, {QStringLiteral("exposureMs"), exposureMs}},
                            errorMessage, Coalesce::Replace, target);
        if (m_configurationOperationRunning || target.isEmpty())
        {
            return false;
        }
        const bool ok = m_managers->hardwareRuntime->setExposure(target, exposureMs, errorMessage);
        if (ok)
        {
            emit deviceStateChanged();
        }
        return action.done(ok);
    }

    // Apply an ROI rectangle to a camera
    bool ScopeOneCore::setROI(const QString& cameraId, int x, int y, int width, int height)
    {
        const QString target = cameraId.trimmed();
        ActionRecord action(this, QStringLiteral("set_roi"),
                            {{QStringLiteral("camera"), target}, {QStringLiteral("x"), x}, {QStringLiteral("y"), y},
                             {QStringLiteral("width"), width}, {QStringLiteral("height"), height}});
        if (m_configurationOperationRunning || target.isEmpty())
        {
            return false;
        }
        const bool ok = m_managers->hardwareRuntime->setROI(target, x, y, width, height);
        if (ok)
        {
            clearLiveFrames(target);
            emit deviceStateChanged();
        }
        return action.done(ok);
    }

    // Apply a centered ROI with half the current width and height
    bool ScopeOneCore::setHalfROI(const QString& cameraId)
    {
        const QString target = cameraId.trimmed();
        ActionRecord action(this, QStringLiteral("set_half_roi"), {{QStringLiteral("camera"), target}});
        if (m_configurationOperationRunning
            || target.isEmpty()
            || target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0)
        {
            return false;
        }

        int originX = 0;
        int originY = 0;
        int sourceWidth = 0;
        int sourceHeight = 0;
        if (!getROI(target, originX, originY, sourceWidth, sourceHeight)
            || sourceWidth <= 0
            || sourceHeight <= 0)
        {
            const ImageFrame frame = graphFrame(rawLayerKey(target));
            if (!frame.isValid())
            {
                return false;
            }
            sourceWidth = frame.width;
            sourceHeight = frame.height;
        }

        const int width = qMax(1, sourceWidth / 2);
        const int height = qMax(1, sourceHeight / 2);
        const int x = originX + (sourceWidth - width) / 2;
        const int y = originY + (sourceHeight - height) / 2;
        return action.done(setROI(target, x, y, width, height));
    }

    bool ScopeOneCore::clearROI(const QString& cameraId)
    {
        const QString target = cameraId.trimmed();
        ActionRecord action(this, QStringLiteral("clear_roi"), {{QStringLiteral("camera"), target}});
        if (m_configurationOperationRunning || target.isEmpty())
        {
            return false;
        }
        const QStringList targets = target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0
                                        ? m_cameraIds
                                        : QStringList{target};
        if (targets.isEmpty())
        {
            return false;
        }

        bool ok = true;
        bool changed = false;
        for (const QString& cameraId : targets)
        {
            if (!m_managers->hardwareRuntime->clearROI(cameraId))
            {
                ok = false;
                continue;
            }
            clearLiveFrames(cameraId);
            changed = true;
        }
        if (changed)
        {
            emit deviceStateChanged();
        }
        return action.done(ok);
    }

    // Read the active hardware ROI rectangle from a camera
    bool ScopeOneCore::getROI(const QString& cameraId, int& x, int& y, int& width, int& height)
    {
        const QString target = cameraId.trimmed();
        if (m_configurationOperationRunning || target.isEmpty())
        {
            return false;
        }
        return m_managers->hardwareRuntime->getROI(target, x, y, width, height);
    }

    // List signal sources discovered through drivers
    QList<SignalSourceDescriptor> ScopeOneCore::signalSources() const
    {
        return m_managers->signalSourceManager->sources();
    }

    // Start one external signal source and optionally enable scan reconstruction
    bool ScopeOneCore::startSignalTrace(const SignalAcquisitionConfig& config,
                                        QString* errorMessage)
    {
        const QString sourceId = config.sourceId.trimmed();
        ActionRecord action(this, QStringLiteral("start_signal_trace"),
                            {{QStringLiteral("sourceId"), sourceId},
                             {QStringLiteral("sampleIntervalSeconds"), config.sampleIntervalSeconds},
                             {QStringLiteral("durationMs"), config.durationMs},
                             {QStringLiteral("scanImage"), config.scanImage.enabled},
                             {QStringLiteral("sourceSettings"), QJsonObject::fromVariantMap(config.sourceSettings)}},
                            errorMessage);
        std::shared_ptr<internal::ScanImageAssembler> assembler;
        if (config.scanImage.enabled)
        {
            assembler = std::make_shared<internal::ScanImageAssembler>(sourceId, config.scanImage);
            if (!assembler->isValid())
            {
                if (errorMessage)
                {
                    *errorMessage = QStringLiteral("Invalid scan image configuration");
                }
                return false;
            }
        }

        if (!m_managers->signalSourceManager->startTrace(config, errorMessage))
        {
            return false;
        }

        if (assembler)
        {
            m_managers->scanImageAssemblers.insert(sourceId, std::move(assembler));
            QString baseName = QFileInfo(
                config.sourceSettings.value(QStringLiteral("filePath")).toString())
                                   .completeBaseName();
            if (baseName.isEmpty())
            {
                baseName = QStringLiteral("scan_")
                    + QDateTime::currentDateTime().toString(
                        QStringLiteral("yyyyMMdd_hhmmss_zzz"));
            }
            else
            {
                baseName += QStringLiteral("_scan");
            }
            Managers::ScanImageSessionState state;
            state.baseName = baseName;
            m_managers->scanImageSessions.insert(sourceId, std::move(state));
        }
        else
        {
            m_managers->scanImageAssemblers.remove(sourceId);
            m_managers->scanImageSessions.remove(sourceId);
        }
        return action.done(true);
    }

    void ScopeOneCore::stopSignalTrace(const QString& sourceId)
    {
        ActionRecord action(this, QStringLiteral("stop_signal_trace"), {{QStringLiteral("sourceId"), sourceId}});
        m_managers->signalSourceManager->stopTrace(sourceId);
        action.done(true);
    }

    SignalSourceState ScopeOneCore::signalSourceState(const QString& sourceId) const
    {
        return m_managers->signalSourceManager->state(sourceId);
    }

    QString ScopeOneCore::signalSourceStateMessage(const QString& sourceId) const
    {
        return m_managers->signalSourceManager->stateMessage(sourceId);
    }

    QList<DaqDeviceDescriptor> ScopeOneCore::daqDevices() const
    {
        return m_managers->daqDeviceManager->devices();
    }

    bool ScopeOneCore::startDaqSession(const DaqSessionConfig& config,
                                       QString* errorMessage)
    {
        // The task names; the waveforms are too large for the log
        QJsonArray tasks;
        for (const auto& task : config.rasterScans) tasks.append(task.name);
        for (const auto& task : config.pulseTasks) tasks.append(task.name);
        for (const auto& task : config.analogTasks) tasks.append(task.name);
        for (const auto& task : config.digitalTasks) tasks.append(task.name);
        ActionRecord action(this, QStringLiteral("start_daq_session"),
                            {{QStringLiteral("deviceId"), config.deviceId}, {QStringLiteral("tasks"), tasks}},
                            errorMessage);
        return action.done(m_managers->daqDeviceManager->start(config, errorMessage));
    }

    void ScopeOneCore::stopDaqSession(const QString& deviceId)
    {
        ActionRecord action(this, QStringLiteral("stop_daq_session"), {{QStringLiteral("deviceId"), deviceId}});
        m_managers->daqDeviceManager->stop(deviceId);
        action.done(true);
    }

    QString ScopeOneCore::daqStateMessage(const QString& deviceId) const
    {
        return m_managers->daqDeviceManager->stateMessage(deviceId);
    }

    void ScopeOneCore::handleSignalTimeSeries(const TimeSeriesChunk& chunk)
    {
        emit signalTimeSeriesReady(chunk);
    }

    void ScopeOneCore::handleTimestampedSignalEvents(const TimestampedEventChunk& chunk)
    {
        const auto assembler = m_managers->scanImageAssemblers.value(chunk.sourceId);
        if (assembler)
        {
            publishScanFrames(chunk.sourceId, assembler->append(chunk));
        }
    }

    void ScopeOneCore::publishScanFrames(const QString& sourceId,
                                         const QList<ImageFrame>& frames)
    {
        if (frames.isEmpty())
        {
            return;
        }

        auto stateIt = m_managers->scanImageSessions.find(sourceId);
        if (stateIt == m_managers->scanImageSessions.end())
        {
            return;
        }

        const QString scanSourceId = QStringLiteral("scan:%1").arg(sourceId);
        QList<ImageFrame> normalizedFrames;
        normalizedFrames.reserve(frames.size());
        for (const ImageFrame& sourceFrame : frames)
        {
            ImageFrame frame = sourceFrame;
            frame.cameraId = scanSourceId;
            publishStaticFrame(scanSourceId, frame,
                               QStringLiteral("Scan %1").arg(sourceId));
            normalizedFrames.append(std::move(frame));
        }

        if (!stateIt->session)
        {
            ExperimentPlan plan;
            plan.streamToDisk = false;
            plan.baseName = stateIt->baseName;
            stateIt->session = createFrameSession(normalizedFrames, plan);
            if (!stateIt->session)
            {
                return;
            }
            stateIt->session->setRunState(ExperimentRunState::Running);
        }
        else
        {
            const QString cameraId = normalizedFrames.constFirst().cameraId;
            quint64 sequenceIndex = static_cast<quint64>(
                stateIt->session->recordedFrameCount(cameraId));
            for (const ImageFrame& frame : normalizedFrames)
            {
                if (!stateIt->session->appendImageFrame(frame))
                {
                    continue;
                }
                AcquisitionEventRecord record;
                record.event.sequenceIndex = sequenceIndex;
                record.event.timeIndex = static_cast<int>(sequenceIndex);
                record.event.cameraIds = {cameraId};
                record.startedTimestampNs = frame.timestampNs;
                record.completedTimestampNs = frame.timestampNs;
                record.succeeded = true;
                record.frames.insert(cameraId, frameRecordFromImageFrame(frame));
                stateIt->session->appendEventRecord(record);
                ++sequenceIndex;
            }
            ExperimentPlan plan = stateIt->session->capturePlan();
            plan.framesPerBurst = static_cast<int>(
                stateIt->session->recordedFrameCount(cameraId));
            stateIt->session->setCapturePlan(plan);
        }
        stateIt->lastTimestampNs = normalizedFrames.constLast().timestampNs;
    }

    void ScopeOneCore::finishScanImageSession(const QString& sourceId,
                                              ExperimentRunState finalState,
                                              const QString& message)
    {
        const auto assembler = m_managers->scanImageAssemblers.value(sourceId);
        if (assembler)
        {
            publishScanFrames(sourceId, assembler->finish());
        }

        auto stateIt = m_managers->scanImageSessions.find(sourceId);
        if (stateIt == m_managers->scanImageSessions.end())
        {
            return;
        }
        if (!stateIt->session)
        {
            m_managers->scanImageSessions.erase(stateIt);
            m_managers->scanImageAssemblers.remove(sourceId);
            return;
        }

        const auto session = stateIt->session;
        session->setRunState(
            finalState,
            stateIt->lastTimestampNs,
            finalState == ExperimentRunState::Failed ? message : QString());
        registerRecordingSession(session);
        m_managers->scanImageSessions.erase(stateIt);
        m_managers->scanImageAssemblers.remove(sourceId);
        emit scanImageSessionReady(session);
    }

    // Track the active line profile request for future frames
    void ScopeOneCore::setLineProfile(const QString& cameraId,
                                      const QPoint& start,
                                      const QPoint& end,
                                      bool processed,
                                      bool toolSource)
    {
        const QString trimmedCameraId = cameraId.trimmed();
        if (trimmedCameraId.isEmpty())
        {
            clearLineProfile();
            return;
        }

        m_activeLineProfile.sourceId = trimmedCameraId;
        m_activeLineProfile.start = start;
        m_activeLineProfile.end = end;
        m_activeLineProfile.processed = processed;
        m_activeLineProfile.toolSource = toolSource;
        m_activeLineProfile.staticSource = false;
        m_activeLineProfile.active = true;
        m_lineProfileUpdateTimer.invalidate();

        const ImageFrame frame = graphFrame(toolSource ? toolLayerKey(trimmedCameraId)
                                            : processed ? processedLayerKey(trimmedCameraId)
                                                        : rawLayerKey(trimmedCameraId));
        if (frame.isValid())
        {
            updateLineProfile(trimmedCameraId, processed && !toolSource, toolSource, frame);
        }
    }

    // Compute a line profile from a static graph source
    void ScopeOneCore::setStaticLineProfile(const QString& sourceId, const QPoint& start, const QPoint& end)
    {
        const QString trimmedSourceId = sourceId.trimmed();
        if (trimmedSourceId.isEmpty())
        {
            clearLineProfile();
            return;
        }

        m_activeLineProfile = ActiveLineProfile{};
        m_activeLineProfile.sourceId = trimmedSourceId;
        m_activeLineProfile.start = start;
        m_activeLineProfile.end = end;
        m_activeLineProfile.staticSource = true;
        m_activeLineProfile.active = true;

        const ImageFrame frame = graphFrame(staticLayerKey(trimmedSourceId));
        if (!frame.isValid() || !updateStaticLineProfile(trimmedSourceId, frame))
        {
            clearLineProfile();
        }
    }

    void ScopeOneCore::clearLineProfile()
    {
        const bool wasActive = m_activeLineProfile.active;
        m_activeLineProfile = ActiveLineProfile{};
        m_lineProfileUpdateTimer.invalidate();
        m_imageSceneModel->clearRole(DocumentMarkupRole::CrossSection);
        if (wasActive)
        {
            emit lineProfileCleared();
        }
    }

    // Keep line profile analysis synchronized with the active scene markup
    void ScopeOneCore::syncLineProfileFromScene()
    {
        for (const ImageSceneModel::Markup& markup : m_imageSceneModel->markups())
        {
            if (markup.role != DocumentMarkupRole::CrossSection
                || markup.type != DocumentMarkupType::Line)
            {
                continue;
            }
            if (markup.layerKind == DocumentLayerKind::Static
                || markup.layerKind == DocumentLayerKind::Gallery)
            {
                setStaticLineProfile(markup.sourceId, markup.start, markup.end);
            }
            else
            {
                setLineProfile(markup.sourceId,
                               markup.start,
                               markup.end,
                               markup.layerKind == DocumentLayerKind::Processed,
                               markup.layerKind == DocumentLayerKind::Tool);
            }
            return;
        }
        clearLineProfile();
    }

    // Publish raw frames and start dependent processing work
    void ScopeOneCore::handleIncomingRawFrame(const ImageFrame& frame)
    {
        const QString cameraId = frame.cameraId.trimmed();
        if (!frame.isValid() || cameraId.isEmpty())
        {
            return;
        }
        if (!m_cameraIds.contains(cameraId))
        {
            return;
        }

        ImageFrame normalizedFrame(frame);
        normalizedFrame.cameraId = cameraId;
        const QString layerKey = rawLayerKey(cameraId);
        m_imageSceneModel->updateLayerFrame(layerKey, normalizedFrame);
        m_frameGraph.publishLatest(FrameGraphStream::Raw, normalizedFrame);
        emit newRawFrameReady(normalizedFrame);
        queuePreviewRawFrame(normalizedFrame);
        scheduleHistogramStats(layerKey, normalizedFrame);
        updateLineProfile(cameraId, false, false, normalizedFrame);

        QStringList snapIds;
        for (PendingSnap& pending : m_pendingSnaps)
        {
            const auto after = pending.previewAfterNs.constFind(cameraId);
            if (after != pending.previewAfterNs.constEnd() && normalizedFrame.timestampNs >= after.value()
                && !pending.frames.contains(cameraId))
            {
                snapIds.append(pending.id);
            }
        }
        for (const QString& snapId : snapIds)
        {
            addSnapFrame(snapId, normalizedFrame);
        }
    }

    // Submits one acquisition frame without crossing the UI event queue
    void ScopeOneCore::submitProcessingFrame(const ImageFrame& frame, quint64 processingToken)
    {
        if (!frame.isValid()
            || !m_managers->processingManager->isRealTimeProcessingEnabled()
            || (!m_realTimeProcessingSource.isEmpty()
                && frame.cameraId != m_realTimeProcessingSource))
        {
            return;
        }
        if (processingToken == 0)
        {
            m_managers->processingManager->processFrameAsync(frame);
            return;
        }
        const QString cameraId = frame.cameraId;
        m_managers->processingManager->processFrameAsync(
            frame,
            processingToken,
            [this, cameraId, processingToken]()
            {
                return m_managers->hardwareRuntime->isProcessingFrameTokenCurrent(
                    cameraId,
                    processingToken);
            });
    }

    // Publishes every completed frame and coalesces main thread state updates
    void ScopeOneCore::handleProcessedFrame(const ImageFrame& frame)
    {
        if (!frame.isValid())
        {
            return;
        }

        bool queueFlush = false;
        {
            QMutexLocker locker(&m_managers->processedDeliveryMutex);
            if (!m_managers->processingManager->isRealTimeProcessingEnabled())
            {
                return;
            }
            Managers::PendingProcessedFrame& pending =
                m_managers->pendingProcessedFrames[frame.cameraId];
            pending.frame = frame;
            ++pending.completedCount;
            if (!m_managers->processedFlushQueued)
            {
                m_managers->processedFlushQueued = true;
                queueFlush = true;
            }
        }
        if (queueFlush)
        {
            QMetaObject::invokeMethod(this,
                                      [this]() { schedulePreviewFlush(); },
                                      Qt::QueuedConnection);
        }
    }

    // Applies only the latest processed frame per camera on the main thread
    void ScopeOneCore::flushProcessedFrames()
    {
        QHash<QString, Managers::PendingProcessedFrame> frames;
        {
            QMutexLocker locker(&m_managers->processedDeliveryMutex);
            frames.swap(m_managers->pendingProcessedFrames);
            m_managers->processedFlushQueued = false;
        }

        for (auto it = frames.constBegin(); it != frames.constEnd(); ++it)
        {
            const ImageFrame& frame = it.value().frame;
            const QString layerKey = processedLayerKey(frame.cameraId);
            recordLayerFrame(layerKey, it.value().completedCount);
            m_imageSceneModel->updateLayerFrame(layerKey, frame);
            m_frameGraph.publishLatest(FrameGraphStream::Processed, frame);
            m_pendingPreviewProcessedFrames.insert(frame.cameraId, frame);
            scheduleHistogramStats(layerKey, frame);
            updateLineProfile(frame.cameraId, true, false, frame);
        }
    }

    // Queue the newest raw frame for the display path
    void ScopeOneCore::queuePreviewRawFrame(const ImageFrame& frame)
    {
        m_pendingPreviewRawFrames.insert(frame.cameraId, frame);
        schedulePreviewFlush();
    }

    // Schedule one display update of the newest frames, at most once per refresh of the display
    void ScopeOneCore::schedulePreviewFlush()
    {
        if (m_previewFlushTimer->isActive())
        {
            return;
        }

        qint64 delayMs = 0;
        if (m_previewPublishTimer.isValid())
        {
            delayMs = qMax(qint64{0},
                           internal::previewFrameIntervalMs() - m_previewPublishTimer.elapsed());
        }
        m_previewFlushTimer->start(static_cast<int>(delayMs));
    }

    // Flush the newest raw processed and tool frames in one display update
    void ScopeOneCore::flushPreviewFrames()
    {
        m_previewPublishTimer.restart();
        flushProcessedFrames();
        QHash<QString, ImageFrame> rawFrames;
        QHash<QString, ImageFrame> processedFrames;
        QHash<QString, ImageFrame> toolFrames;
        rawFrames.swap(m_pendingPreviewRawFrames);
        processedFrames.swap(m_pendingPreviewProcessedFrames);
        toolFrames.swap(m_pendingPreviewToolFrames);
        for (auto it = rawFrames.constBegin(); it != rawFrames.constEnd(); ++it)
        {
            emit previewRawFrameReady(it.value());
        }
        for (auto it = processedFrames.constBegin(); it != processedFrames.constEnd(); ++it)
        {
            emit previewProcessedFrameReady(it.value());
        }
        for (auto it = toolFrames.constBegin(); it != toolFrames.constEnd(); ++it)
        {
            emit previewToolFrameReady(it.value());
        }
    }

    ImageFrame ScopeOneCore::positionFrame(const QString& cameraId, int positionIndex) const
    {
        return m_managers->recordingManager->positionFrame(cameraId.trimmed(), positionIndex);
    }

    // Return the latest frame for one graph layer key
    ImageFrame ScopeOneCore::graphFrame(const QString& layerKey) const
    {
        const QString trimmedLayerKey = layerKey.trimmed();
        const QString sourceId = sourceIdFromLayerKey(trimmedLayerKey).trimmed();
        if (sourceId.isEmpty())
        {
            return {};
        }

        if (isRawLayerKey(trimmedLayerKey))
        {
            return m_frameGraph.latest(FrameGraphStream::Raw, sourceId);
        }
        if (isProcessedLayerKey(trimmedLayerKey))
        {
            return m_frameGraph.latest(FrameGraphStream::Processed, sourceId);
        }
        if (isStaticLayerKey(trimmedLayerKey))
        {
            return m_frameGraph.latest(FrameGraphStream::Static, sourceId);
        }
        if (isToolLayerKey(trimmedLayerKey))
        {
            return m_frameGraph.latest(FrameGraphStream::Tool, sourceId);
        }
        if (trimmedLayerKey.startsWith(QStringLiteral("external:")))
        {
            return m_frameGraph.latest(FrameGraphStream::External, sourceId);
        }
        return {};
    }

    // Return latest valid frames for several graph layer keys
    QList<ImageFrame> ScopeOneCore::graphFrames(const QStringList& layerKeys) const
    {
        QList<ImageFrame> frames;
        frames.reserve(layerKeys.size());
        for (const QString& layerKey : layerKeys)
        {
            ImageFrame frame = graphFrame(layerKey);
            if (frame.isValid())
            {
                frames.append(std::move(frame));
            }
        }
        return frames;
    }

    // Read one pixel from a named frame graph layer
    bool ScopeOneCore::graphPixelValue(const QString& layerKey, const QPoint& imagePos, int& value) const
    {
        return sampleFrameValue(graphFrame(layerKey), imagePos, value);
    }

    // Build a recording session from frames
    std::shared_ptr<ScopeOneCore::RecordingSessionData> ScopeOneCore::createFrameSession(
        const QList<ImageFrame>& frames,
        const ExperimentPlan& capturePlan)
    {
        ExperimentPlan plan = capturePlan;
        QStringList frameCameraIds;
        for (const ImageFrame& frame : frames)
        {
            const QString cameraId = frame.cameraId.trimmed();
            if (!cameraId.isEmpty() && !frameCameraIds.contains(cameraId))
            {
                frameCameraIds.append(cameraId);
            }
        }
        plan.pixelSizeUm = frameCameraIds.size() == 1 ? cameraPixelSizeUm(frameCameraIds.first()) : 0.0;
        plan.configPath = m_loadedConfigPath;
        plan.configSha256 = m_loadedConfigSha256;
        plan.processing = processingRecipe();
        const QJsonObject deviceProperties = buildDevicePropertyMetadata(*this);
        auto session = RecordingSessionData::fromImageFrames(frames, plan);
        if (session)
        {
            session->setCameraPixelSizesUm(cameraPixelSizesUm(session->cameraIds()));
            session->setCameraSettings(cameraSettings(session->cameraIds(), deviceProperties));
            SoftwareSnapshot software;
            software.applicationVersion = QCoreApplication::applicationVersion();
            software.coreVersion = getVersion();
            software.mmCoreVersion = getMMCoreVersion();
            software.libTiffVersion = getLibTiffVersion();
            software.zlibVersion = getZlibVersion();
            software.operatingSystem = QSysInfo::prettyProductName();
            session->setSoftwareSnapshot(software);
            session->setDeviceProperties(deviceProperties);
            registerRecordingSession(session);
        }
        return session;
    }

    // Publish a static frame source to the central graph
    ImageFrame ScopeOneCore::publishStaticFrame(const QString& sourceId,
                                                const ImageFrame& frame,
                                                const QString& displayName)
    {
        const ImageFrame storedFrame = m_frameGraph.publishLatest(
            FrameGraphStream::Static, sourceId, frame);
        if (!storedFrame.isValid())
        {
            return {};
        }
        const QString layerKey = staticLayerKey(storedFrame.cameraId);
        const DocumentLayerKind kind = storedFrame.cameraId.startsWith(QStringLiteral("gallery:"))
                                           ? DocumentLayerKind::Gallery
                                           : DocumentLayerKind::Static;
        ensureSceneLayer(layerKey,
                         storedFrame.cameraId,
                         displayName.trimmed().isEmpty() ? storedFrame.cameraId : displayName.trimmed(),
                         kind);
        m_imageSceneModel->setLayerName(
            layerKey,
            displayName.trimmed().isEmpty() ? storedFrame.cameraId : displayName.trimmed());
        m_imageSceneModel->updateLayerFrame(layerKey, storedFrame);
        m_imageSceneModel->setLayerVisible(layerKey, true);
        m_latestHistogramStats.remove(layerKey);
        scheduleHistogramStats(layerKey, storedFrame);
        if (!updateStaticLineProfile(storedFrame.cameraId, storedFrame))
        {
            clearLineProfile();
        }
        emit staticFramePublished(storedFrame.cameraId, displayName.trimmed(), storedFrame);
        return storedFrame;
    }

    int ScopeOneCore::layerSliceCount(const QString& layerKey) const
    {
        const QString sourceId = sourceIdFromLayerKey(layerKey.trimmed());
        return static_cast<int>(m_layerStacks.value(sourceId).size());
    }

    void ScopeOneCore::recordLayerFrame(const QString& layerKey, quint64 count)
    {
        QMutexLocker locker(&m_layerFrameRateMutex);
        m_layerFrameCounts[layerKey] += count;
    }

    QString ScopeOneCore::layerInfo(const QString& layerKey) const
    {
        DocumentLayer layer;
        if (!m_imageSceneModel->findLayer(layerKey, layer) || layer.width <= 0 || layer.height <= 0)
        {
            return {};
        }
        if (layer.kind == DocumentLayerKind::Static || layer.kind == DocumentLayerKind::Gallery)
        {
            return QStringLiteral("%1x%2").arg(layer.width).arg(layer.height);
        }
        QMutexLocker locker(&m_layerFrameRateMutex);
        return QStringLiteral("%1x%2 @ %3 FPS")
            .arg(layer.width)
            .arg(layer.height)
            .arg(m_layerFrameRates.value(layerKey), 0, 'f', 1);
    }

    void ScopeOneCore::updateLayerFrameRates()
    {
        const double elapsedSeconds = static_cast<double>(m_layerFrameRateElapsed.restart()) / 1000.0;
        QMap<QString, double> frameRates;
        {
            QMutexLocker locker(&m_layerFrameRateMutex);
            frameRates = m_layerFrameRates;
            for (auto it = frameRates.begin(); it != frameRates.end(); ++it)
            {
                it.value() = 0.0;
            }
            for (auto it = m_layerFrameCounts.cbegin(); it != m_layerFrameCounts.cend(); ++it)
            {
                frameRates[it.key()] = static_cast<double>(it.value()) / elapsedSeconds;
            }
            m_layerFrameCounts.clear();
            m_layerFrameRates = frameRates;
        }
        emit layerFrameRatesUpdated(frameRates);
    }

    // The rates are only recomputed every few seconds, so a stopped camera kept showing its old rate
    // until then. Its raw and processed rates are set to zero as soon as its preview stops.
    void ScopeOneCore::zeroStoppedLayerFrameRates()
    {
        const QStringList running = runningPreviewCameraIds();
        QMap<QString, double> frameRates;
        bool changed = false;
        {
            QMutexLocker locker(&m_layerFrameRateMutex);
            for (auto it = m_layerFrameRates.begin(); it != m_layerFrameRates.end(); ++it)
            {
                if ((isRawLayerKey(it.key()) || isProcessedLayerKey(it.key()))
                    && it.value() != 0.0
                    && !running.contains(sourceIdFromLayerKey(it.key())))
                {
                    it.value() = 0.0;
                    changed = true;
                }
            }
            // Frames counted before the stop gave the stopped camera a rate again at the next update
            for (auto it = m_layerFrameCounts.begin(); it != m_layerFrameCounts.end();)
            {
                if ((isRawLayerKey(it.key()) || isProcessedLayerKey(it.key()))
                    && !running.contains(sourceIdFromLayerKey(it.key())))
                {
                    it = m_layerFrameCounts.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            frameRates = m_layerFrameRates;
        }
        if (changed)
        {
            emit layerFrameRatesUpdated(frameRates);
        }
    }

    void ScopeOneCore::setLayerSliceIndex(const QString& layerKey, int sliceIndex)
    {
        const QString sourceId = sourceIdFromLayerKey(layerKey.trimmed());
        const ImageFrame& frame = m_layerStacks.constFind(sourceId)->at(static_cast<size_t>(sliceIndex));
        DocumentLayer layer;
        m_imageSceneModel->findLayer(staticLayerKey(sourceId), layer);
        publishStaticFrame(sourceId, frame, layer.name);
    }

    // Open an image file as a frame-backed session
    QList<ScopeOneCore::ImageSeries> ScopeOneCore::imageSeries(const QString& filePath)
    {
        const QString path = QDir::cleanPath(filePath.trimmed());
        const QString text = tiffDescription(path);
        if (text.isEmpty())
        {
            return {};
        }
        return omeSeries(text, cv::imcount(path.toStdString(), cv::IMREAD_UNCHANGED));
    }

    void ScopeOneCore::openImage(const QString& filePath, int series)
    {
        const QString cleanedPath = QDir::cleanPath(filePath.trimmed());
        const QFileInfo fileInfo(cleanedPath);
        if (cleanedPath.isEmpty() || !fileInfo.isFile())
        {
            emit imageOpenFinished(
                filePath,
                {},
                QStringLiteral("File does not exist: %1").arg(filePath));
            return;
        }

        emit imageOpenProgress(
            filePath,
            0,
            QStringLiteral("Reading %1...").arg(fileInfo.fileName()));

        auto* watcher = new QFutureWatcher<ImageOpenTask>(this);
        connect(watcher, &QFutureWatcher<ImageOpenTask>::finished,
                this, [this, watcher]()
                {
                    ImageOpenTask task = watcher->result();
                    if (!task.errorMessage.isEmpty())
                    {
                        emit imageOpenFinished(
                            task.filePath,
                            {},
                            task.errorMessage);
                        watcher->deleteLater();
                        return;
                    }

                    QList<ImageFrame> frames;
                    frames.reserve(static_cast<qsizetype>(task.slices.size()));
                    for (ImageFrame& frame : task.slices)
                    {
                        frames.append(std::move(frame));
                    }
                    ExperimentPlan plan;
                    plan.cameraIds = {task.sourceId};
                    plan.baseName = task.displayName;
                    plan.stackChannels = task.channels;
                    plan.stackSlices = task.zSlices;
                    plan.stackFrames = task.frames;
                    plan.stackOrder = task.order;
                    const auto session = createFrameSession(frames, plan);
                    emit imageOpenFinished(
                        task.filePath,
                        session,
                        session ? QString() : QStringLiteral("Failed to open image file"));
                    watcher->deleteLater();
                });

        watcher->setFuture(QtConcurrent::run(
            m_sessionFrameThreadPool.get(),
            [this, cleanedPath, filePath, series]()
            {
                ImageOpenTask task;
                task.filePath = filePath;
                const QFileInfo fileInfo(cleanedPath);
                task.displayName = fileInfo.fileName();
                task.sourceId = QStringLiteral("image:%1_%2")
                                    .arg(fileInfo.completeBaseName())
                                    .arg(s_imageOpenCounter.fetch_add(1));

                auto reportProgress = [this, filePath](int percent, const QString& statusText)
                {
                    QMetaObject::invokeMethod(
                        this,
                        [this, filePath, percent, statusText]()
                        {
                            emit imageOpenProgress(filePath, percent, statusText);
                        },
                        Qt::QueuedConnection);
                };

                const QList<ImageSeries> images = series >= 0 ? imageSeries(cleanedPath) : QList<ImageSeries>{};
                const bool chosen = series >= 0 && series < images.size();
                if (chosen)
                {
                    task.displayName += QStringLiteral(" - %1").arg(images.at(series).name);
                }
                if (!readImageSlices(
                        cleanedPath,
                        task.sourceId,
                        task.slices,
                        [&reportProgress](size_t completed, size_t total)
                        {
                            const int percent = static_cast<int>((completed * 100) / total);
                            reportProgress(
                                percent,
                                QStringLiteral("Converting slice %1 / %2")
                                    .arg(static_cast<qulonglong>(completed))
                                    .arg(static_cast<qulonglong>(total)));
                        },
                        chosen ? static_cast<size_t>(images.at(series).firstPlane) : 0,
                        chosen ? static_cast<size_t>(images.at(series).planeCount) : 0))
                {
                    task.errorMessage = QStringLiteral("Failed to read image file: %1")
                                            .arg(filePath);
                }
                else if (chosen)
                {
                    const StackShape& shape = images.at(series).shape;
                    task.channels = shape.channels;
                    task.zSlices = shape.slices;
                    task.frames = shape.frames;
                    task.order = shape.order;
                }
                else
                {
                    readStackShape(cleanedPath, task.slices.size(), task);
                }
                return task;
            }));
    }

    // Publish the latest frame of a tool-owned realtime stream
    ImageFrame ScopeOneCore::publishToolStreamFrame(const QString& sourceId,
                                                    const ImageFrame& frame,
                                                    const QString& displayName)
    {
        const ImageFrame storedFrame = m_frameGraph.publishLatest(
            FrameGraphStream::Tool, sourceId, frame);
        if (!storedFrame.isValid())
        {
            return {};
        }
        recordLayerFrame(toolLayerKey(sourceId));
        const QString layerKey = toolLayerKey(storedFrame.cameraId);
        // Only a new layer is shown, so a layer the user hid stays hidden while the stream continues
        const bool isNewLayer = m_imageSceneModel->layerIndex(layerKey) < 0;
        ensureSceneLayer(layerKey,
                         storedFrame.cameraId,
                         displayName.trimmed().isEmpty() ? storedFrame.cameraId : displayName.trimmed(),
                         DocumentLayerKind::Tool);
        m_imageSceneModel->setLayerName(
            layerKey,
            displayName.trimmed().isEmpty() ? storedFrame.cameraId : displayName.trimmed());
        m_imageSceneModel->updateLayerFrame(layerKey, storedFrame);
        if (isNewLayer)
        {
            m_imageSceneModel->setLayerVisible(layerKey, true);
        }
        m_latestHistogramStats.remove(layerKey);
        scheduleHistogramStats(layerKey, storedFrame);
        m_pendingPreviewToolFrames.insert(storedFrame.cameraId, storedFrame);
        schedulePreviewFlush();
        updateLineProfile(storedFrame.cameraId, false, true, storedFrame);
        return storedFrame;
    }

    // Publish an externally supplied frame to the central graph
    ImageFrame ScopeOneCore::publishExternalFrame(const QString& sourceId, const ImageFrame& frame)
    {
        const ImageFrame storedFrame = m_frameGraph.publishLatest(
            FrameGraphStream::External, sourceId, frame);
        if (!storedFrame.isValid())
        {
            return {};
        }
        recordLayerFrame(QStringLiteral("external:%1").arg(sourceId.trimmed()));
        return storedFrame;
    }

    // Remove one static frame graph source
    void ScopeOneCore::removeStaticFrame(const QString& sourceId)
    {
        const QString trimmedSourceId = sourceId.trimmed();
        if (trimmedSourceId.isEmpty())
        {
            return;
        }

        const QString layerKey = staticLayerKey(trimmedSourceId);
        m_frameGraph.remove(FrameGraphStream::Static, trimmedSourceId);
        m_layerStacks.remove(trimmedSourceId);
        m_imageSceneModel->removeLayer(layerKey);
        clearLayerAnalysis(layerKey);
        if (m_activeLineProfile.active
            && m_activeLineProfile.staticSource
            && m_activeLineProfile.sourceId == trimmedSourceId)
        {
            clearLineProfile();
        }
        emit staticFrameRemoved(trimmedSourceId);
    }

    // Clear all static frame graph sources
    void ScopeOneCore::clearStaticFrames()
    {
        m_frameGraph.clear(FrameGraphStream::Static);
        m_layerStacks.clear();
        for (const QString& layerId : m_imageSceneModel->layerIds())
        {
            DocumentLayer layer;
            if (m_imageSceneModel->findLayer(layerId, layer)
                && (layer.kind == DocumentLayerKind::Static
                    || layer.kind == DocumentLayerKind::Gallery))
            {
                m_imageSceneModel->removeLayer(layerId);
            }
        }
        clearLayerAnalysisByPrefix(QStringLiteral("static:"));
        if (m_activeLineProfile.active && m_activeLineProfile.staticSource)
        {
            clearLineProfile();
        }
        emit staticFramesCleared();
    }

    // Clear derived analysis data for one layer
    void ScopeOneCore::clearLayerAnalysis(const QString& layerKey)
    {
        const QString trimmedLayerKey = layerKey.trimmed();
        if (trimmedLayerKey.isEmpty())
        {
            return;
        }

        m_latestHistogramStats.remove(trimmedLayerKey);
        m_histogramJobStates.remove(trimmedLayerKey);
        emit layerAnalysisCleared(trimmedLayerKey);
    }

    // Clear derived analysis data for one graph stream
    void ScopeOneCore::clearLayerAnalysisByPrefix(const QString& prefix)
    {
        const QString trimmedPrefix = prefix.trimmed();
        if (trimmedPrefix.isEmpty())
        {
            return;
        }

        QStringList clearedKeys;
        for (const QString& key : m_latestHistogramStats.keys())
        {
            if (key.startsWith(trimmedPrefix))
            {
                m_latestHistogramStats.remove(key);
                if (!clearedKeys.contains(key))
                {
                    clearedKeys.append(key);
                }
            }
        }
        for (const QString& key : m_histogramJobStates.keys())
        {
            if (key.startsWith(trimmedPrefix))
            {
                m_histogramJobStates.remove(key);
                if (!clearedKeys.contains(key))
                {
                    clearedKeys.append(key);
                }
            }
        }
        for (const QString& key : clearedKeys)
        {
            emit layerAnalysisCleared(key);
        }
    }

    // Clear stale live frames for a camera source
    void ScopeOneCore::clearLiveFrames(const QString& cameraId)
    {
        const QString trimmedCameraId = cameraId.trimmed();
        if (trimmedCameraId.isEmpty())
        {
            return;
        }

        m_frameGraph.remove(FrameGraphStream::Raw, trimmedCameraId);
        m_frameGraph.remove(FrameGraphStream::Processed, trimmedCameraId);
        m_frameGraph.remove(FrameGraphStream::Tool, trimmedCameraId);
        {
            QMutexLocker locker(&m_managers->processedDeliveryMutex);
            m_managers->pendingProcessedFrames.remove(trimmedCameraId);
        }
        m_pendingPreviewRawFrames.remove(trimmedCameraId);
        m_pendingPreviewProcessedFrames.remove(trimmedCameraId);
        const QString rawLayerKey = histogramLayerKey(trimmedCameraId, false);
        const QString processedLayerKey = histogramLayerKey(trimmedCameraId, true);
        m_imageSceneModel->clear(rawLayerKey);
        m_imageSceneModel->clear(processedLayerKey);
        clearLayerAnalysis(rawLayerKey);
        clearLayerAnalysis(processedLayerKey);
        if (m_activeLineProfile.active
            && !m_activeLineProfile.staticSource
            && m_activeLineProfile.sourceId == trimmedCameraId)
        {
            clearLineProfile();
        }
        emit liveFramesCleared(trimmedCameraId);
    }

    // Clear all processed graph frames
    void ScopeOneCore::clearProcessedFrames()
    {
        {
            QMutexLocker locker(&m_managers->processedDeliveryMutex);
            m_managers->pendingProcessedFrames.clear();
            m_managers->processedFlushQueued = false;
        }
        m_frameGraph.clear(FrameGraphStream::Processed);
        m_pendingPreviewProcessedFrames.clear();
        for (const QString& cameraId : m_cameraIds)
        {
            const QString layerKey = processedLayerKey(cameraId);
            m_imageSceneModel->clear(layerKey);
            m_imageSceneModel->setLayerVisible(layerKey, false);
        }
        clearLayerAnalysisByPrefix(QStringLiteral("proc:"));
        if (m_activeLineProfile.active
            && !m_activeLineProfile.staticSource
            && m_activeLineProfile.processed)
        {
            clearLineProfile();
        }
        emit processedFramesCleared();
    }

    // Compute public histogram statistics for a frame
    bool ScopeOneCore::computeHistogramStats(const ImageFrame& frame, HistogramStats& stats)
    {
        return computeHistogramStatsInternal(frame, stats);
    }

    // Return histogram statistics for any current frame graph layer
    bool ScopeOneCore::getLayerHistogram(const QString& layerKey, HistogramStats& stats) const
    {
        const QString key = layerKey.trimmed();
        const auto cached = m_latestHistogramStats.constFind(key);
        if (cached != m_latestHistogramStats.constEnd() && cached->hasData())
        {
            stats = cached.value();
            return true;
        }
        return computeHistogramStats(graphFrame(key), stats);
    }

    // Select the layer whose live histogram is consumed by the frontend
    void ScopeOneCore::setActiveHistogramLayer(const QString& layerKey)
    {
        const QString key = layerKey.trimmed();
        if (m_activeHistogramLayerKey == key)
        {
            return;
        }

        const QString previousKey = m_activeHistogramLayerKey;
        m_activeHistogramLayerKey = key;
        if (!previousKey.isEmpty()
            && !m_imageSceneModel->layerAutoStretchEnabled(previousKey))
        {
            m_latestHistogramStats.remove(previousKey);
            auto it = m_histogramJobStates.find(previousKey);
            if (it != m_histogramJobStates.end())
            {
                it->queuedFrame = ImageFrame{};
            }
        }
        if (!key.isEmpty() && !m_imageSceneModel->layerAutoStretchEnabled(key))
        {
            m_latestHistogramStats.remove(key);
        }

        const ImageFrame frame = graphFrame(key);
        if (frame.isValid())
        {
            scheduleHistogramStats(key, frame);
        }
    }

    bool ScopeOneCore::autoLayerLevels(const QString& layerKey)
    {
        const QString key = layerKey.trimmed();
        HistogramStats stats;
        if (!computeHistogramStats(graphFrame(key), stats))
        {
            return false;
        }
        m_latestHistogramStats.insert(key, stats);
        return m_imageSceneModel->setLayerDisplayLevels(
            key, stats.autoMinLevel, stats.autoMaxLevel, stats.maxValue);
    }

    bool ScopeOneCore::fullLayerLevels(const QString& layerKey)
    {
        const QString key = layerKey.trimmed();
        const ImageFrame frame = graphFrame(key);
        if (!frame.isValid())
        {
            return false;
        }
        const int maxValue = frame.maxValue();
        m_imageSceneModel->setLayerAutoStretchEnabled(key, false);
        return m_imageSceneModel->setLayerDisplayLevels(key, 0, maxValue, maxValue);
    }

    bool ScopeOneCore::setLayerAutoStretchEnabled(const QString& layerKey, bool enabled)
    {
        const QString key = layerKey.trimmed();
        if (!m_imageSceneModel->setLayerAutoStretchEnabled(key, enabled))
        {
            return false;
        }
        if (enabled)
        {
            autoLayerLevels(key);
            const ImageFrame frame = graphFrame(key);
            if (frame.isValid())
            {
                scheduleHistogramStats(key, frame);
            }
        }
        else if (m_activeHistogramLayerKey != key)
        {
            auto it = m_histogramJobStates.find(key);
            if (it != m_histogramJobStates.end())
            {
                it->queuedFrame = ImageFrame{};
            }
        }
        return true;
    }

    bool ScopeOneCore::layerAutoStretchEnabled(const QString& layerKey) const
    {
        return m_imageSceneModel->layerAutoStretchEnabled(layerKey);
    }

    // Sample an image-space line from any current frame graph layer
    bool ScopeOneCore::getLineProfile(const QString& layerKey,
                                      const QPoint& start,
                                      const QPoint& end,
                                      QVector<int>& values) const
    {
        values.clear();
        const ImageFrame frame = graphFrame(layerKey);
        if (!frame.isValid())
        {
            return false;
        }
        return sampleLine(start, end, values,
                          [&frame](const QPoint& point, int& value)
                          {
                              return sampleFrameValue(frame, point, value);
                          });
    }

    bool ScopeOneCore::startStageMosaic(const StageMosaicPlan& plan,
                                        QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("start_stage_mosaic"),
                            {{QStringLiteral("cameraId"), plan.cameraId},
                             {QStringLiteral("xyStageId"), plan.xyStageId},
                             {QStringLiteral("rows"), plan.rows},
                             {QStringLiteral("columns"), plan.columns},
                             {QStringLiteral("stepXUm"), plan.stepXUm},
                             {QStringLiteral("stepYUm"), plan.stepYUm},
                             {QStringLiteral("settleMs"), plan.settleMs},
                             {QStringLiteral("returnToStart"), plan.returnToStart},
                             {QStringLiteral("gallerySaveDir"), plan.gallerySaveDir}},
                            errorMessage);
        if (hardwareBusy(errorMessage))
        {
            return false;
        }
        StageMosaicPlan effectivePlan = plan;
        effectivePlan.pixelSizeUm = cameraPixelSizeUm(plan.cameraId);
        if (effectivePlan.pixelSizeUm <= 0.0)
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("Camera scale is not set");
            }
            return false;
        }
        // The tiles span the rectangle from the current position to the far corner. The manager
        // reads that position, as reading it here as well blocked the GUI thread twice.
        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        const QString stage = plan.xyStageId.trimmed();
        const auto checkOrigin = [runtime, stage, &plan](double x, double y, QString* error)
        {
            return runtime->checkXYLimit(stage, x, y, error)
                && runtime->checkXYLimit(stage, x + (plan.columns - 1) * plan.stepXUm,
                                         y + (plan.rows - 1) * plan.stepYUm, error);
        };
        return action.done(m_managers->stageMosaicManager->start(effectivePlan, checkOrigin, errorMessage));
    }

    void ScopeOneCore::cancelStageMosaic()
    {
        ActionRecord action(this, QStringLiteral("cancel_stage_mosaic"), {});
        if (!isStageMosaicRunning())
        {
            action.skip();
        }
        m_managers->stageMosaicManager->cancel();
        action.done(true);
    }

    bool ScopeOneCore::isStageMosaicRunning() const
    {
        return m_managers->stageMosaicManager->isRunning();
    }

    ScopeOneCore::StageMosaicStatus ScopeOneCore::stageMosaicStatus() const
    {
        return m_managers->stageMosaicManager->status();
    }

    QJsonArray ScopeOneCore::skills() const
    {
        return SkillManager::skills();
    }

    bool ScopeOneCore::startSkill(const QString& name,
                                  const QJsonObject& parameters,
                                  QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("run_skill"),
                            {{QStringLiteral("skill"), name},
                             {QStringLiteral("parameters"), parameters}},
                            errorMessage);
        if (hardwareBusy(errorMessage))
        {
            return false;
        }
        if (isSkillRunning())
        {
            if (errorMessage) *errorMessage = QStringLiteral("A skill is already running");
            return false;
        }
        if (isRecording() || !m_managers->activeExperimentId.isEmpty() || isStageMosaicRunning())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Another acquisition is already running");
            return false;
        }
        return action.done(m_managers->skillManager->start(name, parameters, errorMessage));
    }

    void ScopeOneCore::cancelSkill()
    {
        ActionRecord action(this, QStringLiteral("cancel_skill"), {});
        if (!isSkillRunning())
        {
            action.skip();
        }
        m_managers->skillManager->cancel();
        action.done(true);
    }

    bool ScopeOneCore::isSkillRunning() const
    {
        return m_managers->skillManager->isRunning();
    }

    void ScopeOneCore::halt(const QString& reason)
    {
        qWarning().noquote() << reason;
        // A halt that a client asked for is logged with the client by the Local API
        if (!ActionScope::active())
        {
            logAction(QStringLiteral("core"), QStringLiteral("halt"), {{QStringLiteral("reason"), reason}}, true);
        }
        m_haltReason = reason;
        haltDevices();
        {
            // The halt is the one entry of the action log, not each stop it makes
            const ActionScope scope;
            if (!activeExperimentId().isEmpty())
            {
                cancelExperiment(activeExperimentId());
            }
            cancelSkill();
            cancelStageMosaic();
            stopRecording();
            stopPreview(QStringLiteral("All"));
            for (const PendingSnap& pending : QList<PendingSnap>(m_pendingSnaps))
            {
                failSnap(pending.id, QStringLiteral("ScopeOne halted"));
            }
        }
        emit halted(reason);
    }

    // Ends the runs of the devices and turns the light off. The light went off behind the queued stage
    // moves, and not at all while one was pending. The devices are not there to switch while a
    // configuration is loaded, and the end of the load comes here again.
    void ScopeOneCore::haltDevices()
    {
        m_managers->hardwareRuntime->halt();
        if (!m_configurationOperationRunning)
        {
            m_lightsOffThreadPool->start([this]()
            {
                m_managers->hardwareRuntime->lightsOff();
                emit deviceStateChanged();
            });
        }
    }

    void ScopeOneCore::resetHalt()
    {
        logAction(QStringLiteral("core"), QStringLiteral("reset_halt"), {{QStringLiteral("reason"), m_haltReason}}, true);
        m_haltReason.clear();
        emit haltReset();
    }

    double ScopeOneCore::lightExposureS() const
    {
        return m_managers->hardwareRuntime->lightExposureS();
    }

    std::optional<double> ScopeOneCore::lightBudgetS() const
    {
        return m_managers->hardwareRuntime->lightBudgetS();
    }

    std::optional<double> ScopeOneCore::watchdogS() const
    {
        return m_managers->hardwareRuntime->watchdogS();
    }

    // The exposure of each frame is counted as the time the sample was lit, so the budget holds
    // when the light is on only while the camera exposes, as with AutoShutter
    void ScopeOneCore::addLightExposure(const QString& cameraId, quint64 frameCount, double exposureMs)
    {
        const std::optional<double> budget = lightBudgetS();
        if (!budget || (exposureMs <= 0.0 && !readExposure(cameraId, exposureMs)))
        {
            return;
        }
        const double exposureS = lightExposureS() + static_cast<double>(frameCount) * exposureMs / 1000.0;
        m_managers->hardwareRuntime->setLightExposureS(exposureS);
        // Frames of a stopped preview still come in after the halt, which halted again for each.
        // A snap is no acquisition that runs, and snaps lit the sample past the budget without a halt.
        if (exposureS >= *budget && m_haltReason.isEmpty())
        {
            // The exposure counts on after the reset of the halt, and only a load starts it again
            halt(QStringLiteral("The sample got %1 s of exposure and the light budget of %2 s is used up; "
                                "load the configuration again to go on")
                     .arg(exposureS, 0, 'f', 1)
                     .arg(*budget, 0, 'f', 1));
        }
    }

    ScopeOneCore::SkillStatus ScopeOneCore::skillStatus() const
    {
        return m_managers->skillManager->status();
    }

    QString ScopeOneCore::episodeDirectory() const
    {
        return m_managers->episodeDirectory;
    }

    bool ScopeOneCore::setEpisodeDirectory(const QString& directory, QString* errorMessage)
    {
        const QString path = directory.trimmed().isEmpty() ? QString() : QDir::cleanPath(directory.trimmed());
        ActionRecord action(this, QStringLiteral("set_episode_directory"), {{QStringLiteral("directory"), path}},
                            errorMessage);
        if (!path.isEmpty() && !QDir().mkpath(path))
        {
            if (errorMessage) *errorMessage = QStringLiteral("Cannot create %1").arg(path);
            return action.done(false);
        }
        m_managers->episodeDirectory = path;
        return action.done(true);
    }

    // Check whether one layer currently needs continuously refreshed statistics
    bool ScopeOneCore::histogramUpdatesEnabled(const QString& layerKey) const
    {
        const QString key = layerKey.trimmed();
        return !key.isEmpty()
            && (key == m_activeHistogramLayerKey
                || m_imageSceneModel->layerAutoStretchEnabled(key));
    }

    // Schedule rate limited histogram work for one graph layer
    void ScopeOneCore::scheduleHistogramStats(const QString& layerKey, const ImageFrame& frame)
    {
        const QString key = layerKey.trimmed();
        if (key.isEmpty() || !frame.isValid())
        {
            return;
        }
        if (!histogramUpdatesEnabled(key))
        {
            m_latestHistogramStats.remove(key);
            return;
        }

        HistogramJobState& state = m_histogramJobStates[key];
        if (state.inFlight)
        {
            state.queuedFrame = frame;
            return;
        }

        const qint64 elapsedMs = state.lastScheduledTimer.isValid()
                                     ? state.lastScheduledTimer.elapsed()
                                     : kHistogramRefreshIntervalMs;
        if (elapsedMs < kHistogramRefreshIntervalMs)
        {
            state.queuedFrame = frame;
            if (!state.retryScheduled)
            {
                state.retryScheduled = true;
                const int delayMs = static_cast<int>(
                    (std::max)(qint64{1}, kHistogramRefreshIntervalMs - elapsedMs));
                QTimer::singleShot(delayMs, this, [this, key]()
                {
                    auto it = m_histogramJobStates.find(key);
                    if (it == m_histogramJobStates.end())
                    {
                        return;
                    }
                    it->retryScheduled = false;
                    const ImageFrame queuedFrame = it->queuedFrame;
                    it->queuedFrame = ImageFrame{};
                    if (queuedFrame.isValid())
                    {
                        scheduleHistogramStats(key, queuedFrame);
                    }
                });
            }
            return;
        }

        state.inFlight = true;
        state.queuedFrame = ImageFrame{};
        state.lastScheduledTimer.start();
        const quint64 sequence = ++m_nextHistogramSequence;
        state.activeSequence = sequence;

        auto* watcher = new QFutureWatcher<HistogramStats>(this);
        connect(watcher, &QFutureWatcher<HistogramStats>::finished, this,
                [this, watcher, key, sequence]()
                {
                    HistogramStats stats = watcher->result();
                    ImageFrame queuedFrame;

                    auto it = m_histogramJobStates.find(key);
                    if (it != m_histogramJobStates.end() && it->activeSequence == sequence)
                    {
                        it->inFlight = false;
                        if (histogramUpdatesEnabled(key) && stats.hasData())
                        {
                            m_latestHistogramStats.insert(key, stats);
                            if (m_imageSceneModel->layerAutoStretchEnabled(key))
                            {
                                m_imageSceneModel->setLayerDisplayLevels(
                                    key, stats.autoMinLevel, stats.autoMaxLevel, stats.maxValue);
                            }
                            emit layerHistogramReady(key, stats);
                        }
                        if (histogramUpdatesEnabled(key) && it->queuedFrame.isValid())
                        {
                            queuedFrame = it->queuedFrame;
                        }
                        it->queuedFrame = ImageFrame{};
                    }
                    watcher->deleteLater();

                    if (queuedFrame.isValid())
                    {
                        scheduleHistogramStats(key, queuedFrame);
                    }
                });
        watcher->setFuture(QtConcurrent::run(m_histogramThreadPool.get(), [frame]()
        {
            HistogramStats stats;
            ScopeOneCore::computeHistogramStats(frame, stats);
            return stats;
        }));
    }

    // Emit a line profile when the active request matches this frame
    void ScopeOneCore::updateLineProfile(const QString& cameraId,
                                         bool processed,
                                         bool toolSource,
                                         const ImageFrame& frame)
    {
        if (!frame.isValid())
        {
            return;
        }

        if (!m_activeLineProfile.active
            || m_activeLineProfile.staticSource
            || m_activeLineProfile.toolSource != toolSource
            || m_activeLineProfile.processed != processed
            || m_activeLineProfile.sourceId != cameraId)
        {
            return;
        }
        if (m_lineProfileUpdateTimer.isValid()
            && m_lineProfileUpdateTimer.elapsed() < kLineProfileRefreshIntervalMs)
        {
            return;
        }
        m_lineProfileUpdateTimer.restart();

        QVector<int> values;
        if (!sampleLine(m_activeLineProfile.start, m_activeLineProfile.end, values,
                        [&](const QPoint& point, int& value)
                        {
                            return sampleFrameValue(frame, point, value);
                        }))
        {
            return;
        }

        const QString layerKey = m_activeLineProfile.toolSource
                                     ? toolLayerKey(cameraId)
                                     : histogramLayerKey(cameraId, processed);
        emit lineProfileUpdated(cameraId, processed, values);
        emit layerLineProfileUpdated(layerKey, values);
    }

    // Emit a line profile when the active request matches this static source
    bool ScopeOneCore::updateStaticLineProfile(const QString& sourceId, const ImageFrame& frame)
    {
        const QString trimmedSourceId = sourceId.trimmed();
        if (!m_activeLineProfile.active
            || !m_activeLineProfile.staticSource
            || m_activeLineProfile.sourceId != trimmedSourceId)
        {
            return true;
        }
        if (!frame.isValid())
        {
            return false;
        }

        QVector<int> values;
        if (!sampleLine(m_activeLineProfile.start, m_activeLineProfile.end, values,
                        [&](const QPoint& point, int& value)
                        {
                            return sampleFrameValue(frame, point, value);
                        }))
        {
            return false;
        }

        emit layerLineProfileUpdated(staticLayerKey(trimmedSourceId), values);
        return true;
    }

    QStringList ScopeOneCore::xyStageDevices() const
    {
        if (m_configurationOperationRunning)
        {
            return {};
        }
        QStringList devices;
        for (const HardwareDeviceDescriptor& device : hardwareDevices())
        {
            if (device.kind == HardwareDeviceKind::XYStage)
            {
                devices.append(device.deviceId);
            }
        }
        return devices;
    }

    QStringList ScopeOneCore::zStageDevices() const
    {
        if (m_configurationOperationRunning)
        {
            return {};
        }
        QStringList devices;
        for (const HardwareDeviceDescriptor& device : hardwareDevices())
        {
            if (device.kind == HardwareDeviceKind::ZStage)
            {
                devices.append(device.deviceId);
            }
        }
        return devices;
    }

    QString ScopeOneCore::configuredCamera() const
    {
        return m_managers->hardwareRuntime->configuredCamera();
    }

    QString ScopeOneCore::currentXYStageDevice() const
    {
        if (m_configurationOperationRunning)
        {
            return {};
        }
        return m_managers->hardwareRuntime->defaultXYStage();
    }

    QString ScopeOneCore::currentFocusDevice() const
    {
        if (m_configurationOperationRunning)
        {
            return {};
        }
        return m_managers->hardwareRuntime->defaultZStage();
    }

    QString ScopeOneCore::channelGroup() const
    {
        if (m_configurationOperationRunning)
        {
            return {};
        }
        return m_managers->hardwareRuntime->channelGroup();
    }

    // Read the current XY stage position through its provider
    bool ScopeOneCore::readXYPosition(const QString& xyStageLabel, double& x, double& y) const
    {
        x = 0.0;
        y = 0.0;
        const QString label = xyStageLabel.trimmed();
        if (m_configurationOperationRunning || label.isEmpty())
        {
            return false;
        }
        return m_managers->hardwareRuntime->getXYPosition(label, x, y, nullptr);
    }

    // Read the current Z stage position through its provider
    bool ScopeOneCore::readZPosition(const QString& zStageLabel, double& z) const
    {
        z = 0.0;
        const QString label = zStageLabel.trimmed();
        if (m_configurationOperationRunning || label.isEmpty())
        {
            return false;
        }
        return m_managers->hardwareRuntime->getZPosition(label, z, nullptr);
    }

    // Queues one stage command on the serialized hardware worker
    // A move of the app is logged when it finishes, as the Local API logs its moves
    quint64 ScopeOneCore::queueStageMove(
        const QString& deviceLabel,
        std::function<bool(QString*)> command,
        const QString& operation,
        const QJsonObject& parameters,
        Coalesce coalesce,
        std::function<QJsonObject()> position)
    {
        const QString label = deviceLabel.trimmed();
        const bool record = !ActionScope::active();
        if (label.isEmpty()
            || !command
            || m_configurationOperationRunning
            || isRecording()
            || !m_managers->activeExperimentId.isEmpty())
        {
            if (record) recordAction(operation, parameters, false, QStringLiteral("Failed to queue stage move"));
            return 0;
        }

        const quint64 commandId = ++m_nextStageCommandId;
        ++m_pendingStageCommands;
        auto* watcher = new QFutureWatcher<StageTaskResult>(this);
        connect(watcher, &QFutureWatcher<StageTaskResult>::finished,
                this, [this, watcher, commandId, label, record, operation, parameters, coalesce]()
        {
            const StageTaskResult task = watcher->result();
            --m_pendingStageCommands;
            if (record)
            {
                QJsonObject entry = parameters;
                if (!task.position.isEmpty())
                {
                    entry.insert(QStringLiteral("position"), task.position);
                }
                recordAction(operation, entry, task.success, task.errorMessage, coalesce, label);
            }
            if (task.success)
            {
                emit stagePositionChanged();
            }
            emit stageMoveFinished(commandId, label, task.success, task.errorMessage, task.position);
            watcher->deleteLater();
        });

        watcher->setFuture(QtConcurrent::run(
            m_hardwareThreadPool.get(),
            [command = std::move(command), position = std::move(position),
             run = m_managers->hardwareRuntime->currentRun()]()
            {
                // The move runs on the hardware pool, which would lose the run of the skill or
                // mosaic that asked for it, and the device layer then logged nothing. A move of no run
                // is one of its own, so that a halt ends the moves still queued.
                const HardwareRuntime::RunContext runContext(run);
                StageTaskResult task;
                task.success = command(&task.errorMessage);
                // A relative move logged only the step, which did not tell where the stage was
                if (task.success && position)
                {
                    task.position = position();
                }
                return task;
            }));
        return commandId;
    }

    quint64 ScopeOneCore::moveXYRelative(const QString& xyStageLabel, double dx, double dy)
    {
        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        const QString device = xyStageLabel.trimmed();
        return queueStageMove(device, [runtime, device, dx, dy](QString* errorMessage)
        {
            return runtime->setRelativeXYPosition(device, dx, dy, errorMessage);
        }, QStringLiteral("move_xy_relative"),
        {{QStringLiteral("device"), device}, {QStringLiteral("dx"), dx}, {QStringLiteral("dy"), dy}},
        Coalesce::Sum, [runtime, device]()
        {
            double x = 0.0;
            double y = 0.0;
            runtime->getXYPosition(device, x, y);
            return QJsonObject{{QStringLiteral("x"), x}, {QStringLiteral("y"), y}};
        });
    }

    quint64 ScopeOneCore::moveZRelative(const QString& zStageLabel, double dz)
    {
        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        const QString device = zStageLabel.trimmed();
        return queueStageMove(device, [runtime, device, dz](QString* errorMessage)
        {
            return runtime->setRelativeZPosition(device, dz, errorMessage);
        }, QStringLiteral("move_z_relative"),
        {{QStringLiteral("device"), device}, {QStringLiteral("dz"), dz}}, Coalesce::Sum, [runtime, device]()
        {
            double z = 0.0;
            runtime->getZPosition(device, z);
            return QJsonObject{{QStringLiteral("z"), z}};
        });
    }

    quint64 ScopeOneCore::moveXYTo(const QString& xyStageLabel, double x, double y)
    {
        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        const QString device = xyStageLabel.trimmed();
        return queueStageMove(device, [runtime, device, x, y](QString* errorMessage)
        {
            return runtime->setXYPosition(device, x, y, errorMessage);
        }, QStringLiteral("move_xy_to"),
        {{QStringLiteral("device"), device}, {QStringLiteral("x"), x}, {QStringLiteral("y"), y}},
        Coalesce::Replace);
    }

    quint64 ScopeOneCore::moveZTo(const QString& zStageLabel, double z)
    {
        HardwareRuntime* const runtime = m_managers->hardwareRuntime;
        const QString device = zStageLabel.trimmed();
        return queueStageMove(device, [runtime, device, z](QString* errorMessage)
        {
            return runtime->setZPosition(device, z, errorMessage);
        }, QStringLiteral("move_z_to"),
        {{QStringLiteral("device"), device}, {QStringLiteral("z"), z}}, Coalesce::Replace);
    }

    bool ScopeOneCore::setShutterOpen(const QString& shutterLabel,
                                      bool open,
                                      QString* errorMessage)
    {
        if (errorMessage)
        {
            errorMessage->clear();
        }
        const QString device = shutterLabel.trimmed();
        if (m_configurationOperationRunning || device.isEmpty())
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("Invalid shutter target");
            }
            return false;
        }
        const bool ok = m_managers->hardwareRuntime->setShutterOpen(
            device, open, errorMessage);
        if (ok)
        {
            emit deviceStateChanged();
        }
        return ok;
    }

    // List the light source channels declared in the configuration for the loaded devices
    QList<ScopeOneCore::LightSource> ScopeOneCore::lightSources() const
    {
        QList<LightSource> sources;
        if (m_configurationOperationRunning)
        {
            return sources;
        }
        for (const auto& line : m_managers->hardwareRuntime->lightSources())
        {
            sources.append({line.name, line.enableDevice, line.enableProperty, line.onValue, line.offValue,
                            line.powerDevice, line.powerProperty, line.readingDevice, line.readingProperty});
        }
        return sources;
    }

    bool ScopeOneCore::setLightSource(const LightSource& source, QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("set_light_source"),
                            {{QStringLiteral("name"), source.name},
                             {QStringLiteral("enableDevice"), source.enableDevice},
                             {QStringLiteral("enableProperty"), source.enableProperty},
                             {QStringLiteral("onValue"), source.onValue},
                             {QStringLiteral("offValue"), source.offValue},
                             {QStringLiteral("powerDevice"), source.powerDevice},
                             {QStringLiteral("powerProperty"), source.powerProperty},
                             {QStringLiteral("readingDevice"), source.readingDevice},
                             {QStringLiteral("readingProperty"), source.readingProperty}},
                            errorMessage);
        if (!canEditConfiguration(errorMessage)) return false;
        const QStringList fields{source.name, source.powerDevice, source.powerProperty, source.enableDevice,
            source.enableProperty, source.onValue, source.offValue, source.readingDevice, source.readingProperty};
        bool valid = !source.name.isEmpty() && !source.powerDevice.isEmpty() && !source.powerProperty.isEmpty();
        for (const auto& value : fields) valid = valid && HardwareConfiguration::isValidField(value);
        valid = valid && (source.enableDevice.isEmpty() == source.enableProperty.isEmpty())
            && (source.readingDevice.isEmpty() == source.readingProperty.isEmpty());
        if (!source.enableProperty.isEmpty())
            valid = valid && !source.onValue.isEmpty() && !source.offValue.isEmpty() && source.onValue != source.offValue;
        if (!valid)
        {
            if (errorMessage) *errorMessage = QStringLiteral("Invalid light source");
            return false;
        }
        const HardwareConfiguration::LightSource line{source.name, source.enableDevice, source.enableProperty,
            source.onValue, source.offValue, source.powerDevice, source.powerProperty,
            source.readingDevice, source.readingProperty};
        return action.done(finishConfigurationEdit(m_managers->hardwareRuntime->setLightSource(line, errorMessage)));
    }

    QList<HardwareConfiguration::Limit> ScopeOneCore::limits() const
    {
        return m_managers->hardwareRuntime->limits();
    }

    bool ScopeOneCore::checkPlanLimits(const ExperimentPlan& plan, QString* errorMessage) const
    {
        // A plan without events streams preview frames and sets no hardware
        return !planNeedsMdaEvents(plan, !hooks().isEmpty()) || m_managers->hardwareRuntime->checkPlanLimits(plan, errorMessage);
    }

    bool ScopeOneCore::reloadRoles(QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("reload_roles"), {}, errorMessage);
        // An experiment and a mosaic read the shutter role on their own thread, and changing it
        // under them raced on the role strings and swapped the shutter they held open
        if (isRecording() || isStageMosaicRunning() || isSkillRunning())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Roles cannot change while recording, a mosaic or a skill runs");
            return false;
        }
        return action.done(canEditConfiguration(errorMessage)
            && finishConfigurationEdit(m_managers->hardwareRuntime->reloadRoles(errorMessage)));
    }

    // Read the light sources on the hardware thread, so the reads are ordered with load and unload
    QFuture<QList<ScopeOneCore::LightSourceState>> ScopeOneCore::readLightSources(
        const QList<LightSource>& sources, bool settings)
    {
        return QtConcurrent::run(m_hardwareThreadPool.get(), [this, sources, settings]()
        {
            QList<LightSourceState> states;
            for (const LightSource& source : sources)
            {
                LightSourceState state;
                if (settings)
                {
                    state.hasLimits = getPropertyLimits(source.powerDevice, source.powerProperty,
                                                        state.lower, state.upper);
                    if (!source.enableProperty.isEmpty())
                    {
                        state.enable = getPropertyValue(source.enableDevice, source.enableProperty, true);
                    }
                    state.power = getPropertyValue(source.powerDevice, source.powerProperty, true);
                }
                if (!source.readingProperty.isEmpty())
                {
                    state.reading = getPropertyValue(source.readingDevice, source.readingProperty, false);
                }
                states.append(state);
            }
            return states;
        });
    }

    QFuture<QString> ScopeOneCore::setLightSourceEnabled(const QString& name, bool enabled)
    {
        LightSource source;
        for (const auto& line : lightSources())
        {
            if (line.name == name) source = line;
        }
        return writeLightSource(QStringLiteral("set_light_source_enabled"),
                                {{QStringLiteral("name"), name}, {QStringLiteral("enabled"), enabled}},
                                source.enableDevice, source.enableProperty,
                                enabled ? source.onValue : source.offValue);
    }

    QFuture<QString> ScopeOneCore::setLightSourcePower(const QString& name, double power)
    {
        LightSource source;
        for (const auto& line : lightSources())
        {
            if (line.name == name) source = line;
        }
        return writeLightSource(QStringLiteral("set_light_source_power"),
                                {{QStringLiteral("name"), name}, {QStringLiteral("power"), power}},
                                source.powerDevice, source.powerProperty, QString::number(power, 'g', 10));
    }

    // Sets a property of a light source on the hardware thread and logs the operation there
    QFuture<QString> ScopeOneCore::writeLightSource(const QString& operation, const QJsonObject& parameters,
                                                    const QString& deviceLabel, const QString& name,
                                                    const QString& value)
    {
        // The scope counts per thread, so whether the caller holds one is read here
        const bool inScope = ActionScope::active();
        if (m_configurationOperationRunning)
        {
            return QtFuture::makeReadyValueFuture(QStringLiteral("A configuration operation is running"));
        }
        return QtConcurrent::run(m_hardwareThreadPool.get(),
                                 [this, operation, parameters, deviceLabel, name, value, inScope,
                                  run = m_managers->hardwareRuntime->currentRun()]()
        {
            // A skill switches lights inside its scope, and the device layer logs the write under its run
            const HardwareRuntime::RunContext runContext(run);
            std::optional<ActionScope> scope;
            if (inScope) scope.emplace();
            QString error;
            ActionRecord action(this, operation, parameters, &error, Coalesce::Replace,
                                parameters.value(QStringLiteral("name")).toString());
            // Written by the runtime, as setPropertyValue refuses while a stage move is pending, which
            // the hardware thread has behind it
            if (action.done(m_managers->hardwareRuntime->setProperty(deviceLabel, name, value, &error)))
            {
                emit deviceStateChanged();
                return QString{};
            }
            return error.isEmpty() ? QStringLiteral("failed") : error;
        });
    }

    // List configuration groups exposed by registered providers
    QStringList ScopeOneCore::availableConfigGroups() const
    {
        if (m_configurationOperationRunning)
        {
            return {};
        }
        return m_managers->hardwareRuntime->availableConfigGroups();
    }

    // List presets in a provider configuration group
    QStringList ScopeOneCore::availableConfigs(const QString& configGroup) const
    {
        if (m_configurationOperationRunning || configGroup.isEmpty())
        {
            return {};
        }
        return m_managers->hardwareRuntime->availableConfigs(configGroup);
    }

    // Read the current preset for a configuration group
    QString ScopeOneCore::currentConfig(const QString& groupName) const
    {
        if (m_configurationOperationRunning || groupName.isEmpty())
        {
            return {};
        }
        return m_managers->hardwareRuntime->currentConfig(groupName);
    }

    QList<ConfigSetting> ScopeOneCore::configPresetSettings(const QString& groupName, const QString& presetName) const
    {
        if (m_configurationOperationRunning) return {};
        const auto settings = m_managers->hardwareRuntime->configSettings(groupName, presetName);
        return {settings.cbegin(), settings.cend()};
    }

    bool ScopeOneCore::canEditConfiguration(QString* errorMessage) const
    {
        if (hardwareBusy(errorMessage)) return false;
        if (m_configurationState == ConfigurationState::Loaded
            || m_configurationState == ConfigurationState::PartiallyLoaded) return true;
        if (errorMessage) *errorMessage = QStringLiteral("No configuration is loaded");
        return false;
    }

    bool ScopeOneCore::finishConfigurationEdit(bool success)
    {
        if (!success) return false;
        QFile file(m_loadedConfigPath);
        m_loadedConfigSha256 = file.open(QIODevice::ReadOnly)
            ? QString::fromLatin1(QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex())
            : QString{};
        emit hardwareConfigurationChanged();
        publishConfigGroups(availableConfigGroups());
        return true;
    }

    // Reports whether a configuration load or a stage move keeps the hardware from other changes
    bool ScopeOneCore::hardwareBusy(QString* errorMessage) const
    {
        if (!m_configurationOperationRunning && m_pendingStageCommands == 0)
        {
            return false;
        }
        if (errorMessage)
        {
            *errorMessage = m_configurationOperationRunning
                                ? QStringLiteral("A configuration operation is running")
                                : QStringLiteral("A stage command is running");
        }
        return true;
    }

    // Apply a configuration preset while camera previews are paused
    bool ScopeOneCore::setConfig(const QString& groupName,
                                 const QString& configName,
                                 QString* errorMessage)
    {
        if (errorMessage)
        {
            errorMessage->clear();
        }
        ActionRecord action(this, QStringLiteral("set_config"),
                            {{QStringLiteral("group"), groupName}, {QStringLiteral("config"), configName}},
                            errorMessage);
        if (hardwareBusy(errorMessage))
        {
            return false;
        }
        if (groupName.isEmpty() || configName.isEmpty())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Invalid config preset");
            return false;
        }
        const QStringList runningPreviewIds = runningPreviewCameraIds();
        const bool ok = withSuspendedPreviews(this, runningPreviewIds, [&]()
        {
            return m_managers->hardwareRuntime->setConfig(groupName,
                                                          configName,
                                                          errorMessage);
        });
        if (ok)
        {
            emit deviceStateChanged();
        }
        return action.done(ok);
    }

    bool ScopeOneCore::createConfigGroup(const QString& groupName, const QList<ConfigSetting>& properties,
                                         QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("add_config_group"),
                            {{QStringLiteral("group"), groupName},
                             {QStringLiteral("properties"), configSettingsToJson(properties)}},
                            errorMessage);
        return action.done(canEditConfiguration(errorMessage)
            && finishConfigurationEdit(m_managers->hardwareRuntime->createConfigGroup(groupName, properties, errorMessage)));
    }

    bool ScopeOneCore::removeConfigGroup(const QString& groupName, QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("remove_config_group"), {{QStringLiteral("group"), groupName}},
                            errorMessage);
        return action.done(canEditConfiguration(errorMessage)
            && finishConfigurationEdit(m_managers->hardwareRuntime->removeConfigGroup(groupName, errorMessage)));
    }

    bool ScopeOneCore::renameConfigGroup(const QString& groupName, const QString& newName, QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("rename_config_group"),
                            {{QStringLiteral("group"), groupName}, {QStringLiteral("newName"), newName}},
                            errorMessage);
        return action.done(canEditConfiguration(errorMessage)
            && finishConfigurationEdit(m_managers->hardwareRuntime->renameConfigGroup(groupName, newName, errorMessage)));
    }

    bool ScopeOneCore::setConfigPreset(const QString& groupName, const QString& presetName,
                                       const QList<ConfigSetting>& settings, QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("set_config_preset"),
                            {{QStringLiteral("group"), groupName}, {QStringLiteral("preset"), presetName},
                             {QStringLiteral("settings"), configSettingsToJson(settings)}},
                            errorMessage);
        return action.done(canEditConfiguration(errorMessage)
            && finishConfigurationEdit(m_managers->hardwareRuntime->setConfigPreset(
                groupName, presetName, {settings.cbegin(), settings.cend()}, errorMessage)));
    }

    bool ScopeOneCore::removeConfigPreset(const QString& groupName, const QString& presetName, QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("remove_config_preset"),
                            {{QStringLiteral("group"), groupName}, {QStringLiteral("preset"), presetName}},
                            errorMessage);
        return action.done(canEditConfiguration(errorMessage)
            && finishConfigurationEdit(m_managers->hardwareRuntime->removeConfigPreset(groupName, presetName, errorMessage)));
    }

    bool ScopeOneCore::renameConfigPreset(const QString& groupName, const QString& presetName, const QString& newName, QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("rename_config_preset"),
                            {{QStringLiteral("group"), groupName}, {QStringLiteral("preset"), presetName},
                             {QStringLiteral("newName"), newName}},
                            errorMessage);
        return action.done(canEditConfiguration(errorMessage)
            && finishConfigurationEdit(m_managers->hardwareRuntime->renameConfigPreset(
                groupName, presetName, newName, errorMessage)));
    }

    bool ScopeOneCore::setConfigGroupProperties(const QString& groupName, const QList<ConfigSetting>& properties, QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("set_config_group_properties"),
                            {{QStringLiteral("group"), groupName},
                             {QStringLiteral("properties"), configSettingsToJson(properties)}},
                            errorMessage);
        return action.done(canEditConfiguration(errorMessage)
            && finishConfigurationEdit(m_managers->hardwareRuntime->setConfigGroupProperties(groupName, properties, errorMessage)));
    }

    // Read exposure from the active camera path
    bool ScopeOneCore::readExposure(const QString& cameraIdOrAll, double& exposureMs) const
    {
        exposureMs = 0.0;
        const QString target = cameraIdOrAll.trimmed();
        if (m_configurationOperationRunning || target.isEmpty())
        {
            return false;
        }

        return m_managers->hardwareRuntime->getExposure(target, exposureMs);
    }

    // List devices from the unified registry
    QStringList ScopeOneCore::loadedDevices() const
    {
        if (m_configurationOperationRunning)
        {
            return {};
        }
        QStringList devices;
        for (const HardwareDeviceDescriptor& device : hardwareDevices())
        {
            devices.append(device.deviceId);
        }
        return devices;
    }

    // Build one property snapshot list for the UI
    QList<ScopeOneCore::DevicePropertyInfo> ScopeOneCore::deviceProperties(const QString& deviceLabel,
                                                                           bool fromCache) const
    {
        QList<DevicePropertyInfo> properties;
        const QStringList names = devicePropertyNames(deviceLabel);
        properties.reserve(names.size());
        for (const QString& name : names)
        {
            DevicePropertyInfo info;
            info.setName(name);
            info.setValue(getPropertyValue(deviceLabel, name, fromCache));
            info.setType(propertyTypeString(deviceLabel, name));
            info.setReadOnly(isPropertyReadOnly(deviceLabel, name));
            info.setPreInit(isPropertyPreInit(deviceLabel, name));
            info.setAllowedValues(getAllowedPropertyValues(deviceLabel, name));
            double lower = 0.0;
            double upper = 0.0;
            if (getPropertyLimits(deviceLabel, name, lower, upper))
            {
                info.setLimits(lower, upper);
            }
            properties.append(std::move(info));
        }
        return properties;
    }

    // List property names through the matching device backend
    QStringList ScopeOneCore::devicePropertyNames(const QString& deviceLabel) const
    {
        const QString device = deviceLabel.trimmed();
        if (m_configurationOperationRunning || device.isEmpty())
        {
            return {};
        }
        return m_managers->hardwareRuntime->listProperties(device);
    }

    // Read a property value from hardware or cache
    QString ScopeOneCore::getPropertyValue(const QString& deviceLabel, const QString& name, bool fromCache) const
    {
        const QString device = deviceLabel.trimmed();
        const QString property = name.trimmed();
        if (m_configurationOperationRunning || device.isEmpty() || property.isEmpty())
        {
            return {};
        }
        return m_managers->hardwareRuntime->getProperty(device, property, fromCache);
    }

    // Convert backend property types into UI strings
    QString ScopeOneCore::propertyTypeString(const QString& deviceLabel, const QString& name) const
    {
        const QString device = deviceLabel.trimmed();
        const QString property = name.trimmed();
        if (m_configurationOperationRunning || device.isEmpty() || property.isEmpty())
        {
            return QStringLiteral("Unknown");
        }
        return m_managers->hardwareRuntime->getPropertyType(device, property);
    }

    // Check whether a property can be edited
    bool ScopeOneCore::isPropertyReadOnly(const QString& deviceLabel, const QString& name) const
    {
        const QString device = deviceLabel.trimmed();
        const QString property = name.trimmed();
        if (m_configurationOperationRunning || device.isEmpty() || property.isEmpty())
        {
            return true;
        }
        return m_managers->hardwareRuntime->isPropertyReadOnly(device, property);
    }

    // Check whether a property must be set before initialization
    bool ScopeOneCore::isPropertyPreInit(const QString& deviceLabel, const QString& name) const
    {
        const QString device = deviceLabel.trimmed();
        const QString property = name.trimmed();
        if (m_configurationOperationRunning || device.isEmpty() || property.isEmpty())
        {
            return false;
        }
        return m_managers->hardwareRuntime->isPropertyPreInit(device, property);
    }

    // Return allowed values for enumerated properties
    QStringList ScopeOneCore::getAllowedPropertyValues(const QString& deviceLabel, const QString& name) const
    {
        const QString device = deviceLabel.trimmed();
        const QString property = name.trimmed();
        if (m_configurationOperationRunning || device.isEmpty() || property.isEmpty())
        {
            return {};
        }
        return m_managers->hardwareRuntime->getAllowedPropertyValues(device, property);
    }

    // Return numeric limits for range constrained properties
    bool ScopeOneCore::getPropertyLimits(const QString& deviceLabel,
                                         const QString& name,
                                         double& lower,
                                         double& upper) const
    {
        lower = 0.0;
        upper = 0.0;

        const QString device = deviceLabel.trimmed();
        const QString property = name.trimmed();
        if (m_configurationOperationRunning || device.isEmpty() || property.isEmpty())
        {
            return false;
        }
        if (!m_managers->hardwareRuntime->hasPropertyLimits(device, property))
        {
            return false;
        }
        lower = m_managers->hardwareRuntime->getPropertyLowerLimit(device, property);
        upper = m_managers->hardwareRuntime->getPropertyUpperLimit(device, property);
        return true;
    }

    // Collects the changes, as a slider or a device writes one property many times a second
    void ScopeOneCore::noteProperty(const QString& device, const QString& property, const QString& value)
    {
        m_changedProperties.insert({device, property}, value);
        if (!m_settingsTimer->isActive()) m_settingsTimer->start();
    }

    void ScopeOneCore::publishSettings()
    {
        const auto changed = std::exchange(m_changedProperties, {});
        // The values of a load are those that readSettings takes at its end
        if (m_configurationOperationRunning)
        {
            return;
        }
        QSet<QString> devices;
        for (auto it = changed.cbegin(); it != changed.cend(); ++it)
        {
            const auto& [device, property] = it.key();
            devices.insert(device);
            if (property != QStringLiteral("Exposure") || !m_cameraIds.contains(device))
            {
                emit propertyChanged(device, property, it.value());
            }
            else if (const double exposureMs = it.value().toDouble(); m_exposuresMs.value(device) != exposureMs)
            {
                m_exposuresMs.insert(device, exposureMs);
                emit exposureChanged(device, exposureMs);
            }
        }
        QStringList groups;
        for (const QString& group : availableConfigGroups())
        {
            for (const QString& config : availableConfigs(group))
            {
                const auto settings = m_managers->hardwareRuntime->configSettings(group, config);
                if (std::any_of(settings.cbegin(), settings.cend(),
                                [&devices](const ConfigSetting& setting) { return devices.contains(setting.device); }))
                {
                    groups.append(group);
                    break;
                }
            }
        }
        publishConfigGroups(groups);
        publishPixelSizes();
    }

    void ScopeOneCore::publishConfigGroups(const QStringList& groups)
    {
        for (const QString& group : groups)
        {
            const QString config = m_managers->hardwareRuntime->cachedConfig(group);
            if (m_currentConfigs.value(group) != config)
            {
                m_currentConfigs.insert(group, config);
                emit configGroupChanged(group, config);
            }
        }
    }

    // The pixel size follows the objective, the magnifier and the binning, which are properties
    void ScopeOneCore::publishPixelSizes()
    {
        for (const QString& cameraId : m_cameraIds)
        {
            const double pixelSizeUm = cameraPixelSizeUm(cameraId);
            if (m_pixelSizesUm.value(cameraId) != pixelSizeUm)
            {
                m_pixelSizesUm.insert(cameraId, pixelSizeUm);
                emit pixelSizeChanged(cameraId, pixelSizeUm);
            }
        }
    }

    // Takes the settings after a load as published, as config_loaded tells the clients to read them
    void ScopeOneCore::readSettings()
    {
        m_changedProperties.clear();
        m_exposuresMs.clear();
        m_currentConfigs.clear();
        for (const QString& cameraId : m_cameraIds)
        {
            double exposureMs = 0.0;
            m_managers->hardwareRuntime->getExposure(cameraId, exposureMs);
            m_exposuresMs.insert(cameraId, exposureMs);
        }
        for (const QString& group : availableConfigGroups())
        {
            m_currentConfigs.insert(group, m_managers->hardwareRuntime->cachedConfig(group));
        }
        m_pixelSizesUm = cameraPixelSizesUm(m_cameraIds);
    }

    // Set a property and refresh backend state after the device accepts it
    bool ScopeOneCore::setPropertyValue(const QString& deviceLabel,
                                        const QString& name,
                                        const QString& value,
                                        QString* errorMessage)
    {
        const QString device = deviceLabel.trimmed();
        const QString property = name.trimmed();
        ActionRecord action(this, QStringLiteral("set_property"),
                            {{QStringLiteral("device"), device}, {QStringLiteral("property"), property},
                             {QStringLiteral("value"), value}},
                            errorMessage, Coalesce::Replace, device + QLatin1Char('\n') + property);
        if (hardwareBusy(errorMessage))
        {
            return false;
        }
        if (device.isEmpty() || property.isEmpty())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Invalid property target");
            return false;
        }
        // The value is still written, as the cache can lag the device
        if (action.records() && getPropertyValue(device, property, true) == value)
        {
            action.skip();
        }

        const bool ok = m_managers->hardwareRuntime->setProperty(
            device, property, value, errorMessage);
        if (ok)
        {
            emit deviceStateChanged();
        }
        return action.done(ok);
    }

    bool ScopeOneCore::isRealTimeProcessingEnabled() const
    {
        return m_managers->processingManager->isRealTimeProcessingEnabled();
    }

    void ScopeOneCore::setDisplayRefreshRate(double hertz)
    {
        if (hertz <= 0.0)
        {
            return;
        }
        const int intervalMs = qMax(1, static_cast<int>(1000.0 / hertz));
        if (intervalMs != internal::previewFrameIntervalMs())
        {
            m_managers->hardwareRuntime->setPreviewFrameInterval(intervalMs);
        }
    }

    // Toggle live processing without changing the module list
    bool ScopeOneCore::setRealTimeProcessingEnabled(bool enabled)
    {
        ActionRecord action(this, QStringLiteral("set_realtime_processing"), {{QStringLiteral("enabled"), enabled}});
        if (m_configurationOperationRunning)
        {
            return false;
        }
        m_lastProcessingError.clear();
        if (enabled && !m_managers->processingManager->anyModules())
        {
            return false;
        }
        if (m_managers->processingManager->isRealTimeProcessingEnabled() == enabled)
        {
            action.skip();
            if (!m_managers->hardwareRuntime->setHighRateFrameDeliveryEnabled(
                    m_cameraIds, enabled))
            {
                return false;
            }
            if (!enabled)
            {
                clearProcessedFrames();
            }
            return true;
        }
        if (enabled)
        {
            m_managers->processingManager->enableRealTimeProcessing(true);
            if (!m_managers->hardwareRuntime->setHighRateFrameDeliveryEnabled(
                    m_cameraIds, true))
            {
                m_managers->processingManager->enableRealTimeProcessing(false);
                return false;
            }
        }
        else
        {
            if (!m_managers->hardwareRuntime->setHighRateFrameDeliveryEnabled(
                    m_cameraIds, false))
            {
                return false;
            }
            m_managers->processingManager->enableRealTimeProcessing(false);
            clearProcessedFrames();
        }
        emit processingSettingsChanged();
        return action.done(true);
    }

    // Return the configured processing precision exposed to the UI
    ScopeOneCore::ProcessingBitDepth ScopeOneCore::processingBitDepth() const
    {
        return m_managers->processingManager->processingBitDepth() >= 16
                   ? ProcessingBitDepth::Bit16
                   : ProcessingBitDepth::Bit8;
    }

    // Change processing precision and rebuild runtime pipelines
    bool ScopeOneCore::setProcessingBitDepth(ProcessingBitDepth bitDepth)
    {
        const int nextBitDepth = bitDepth == ProcessingBitDepth::Bit16 ? 16 : 8;
        ActionRecord action(this, QStringLiteral("set_processing_bit_depth"), {{QStringLiteral("bitDepth"), nextBitDepth}});
        if (isRealTimeProcessingEnabled())
        {
            return false;
        }
        if (m_managers->processingManager->processingBitDepth() == nextBitDepth)
        {
            action.skip();
            return true;
        }

        m_managers->processingManager->setProcessingBitDepth(nextBitDepth);
        emit processingSettingsChanged();
        return action.done(true);
    }

    QString ScopeOneCore::realTimeProcessingSource() const
    {
        return m_realTimeProcessingSource;
    }

    bool ScopeOneCore::setRealTimeProcessingSource(const QString& cameraId)
    {
        const QString source = cameraId.trimmed();
        ActionRecord action(this, QStringLiteral("set_realtime_processing_source"), {{QStringLiteral("cameraId"), source}});
        if (isRealTimeProcessingEnabled()
            || (!source.isEmpty() && !m_cameraIds.contains(source)))
        {
            return false;
        }
        if (m_realTimeProcessingSource == source)
        {
            action.skip();
            return true;
        }
        m_realTimeProcessingSource = source;
        emit processingSettingsChanged();
        return action.done(true);
    }

    // Captures the processing as a replayable recipe: without a camera the shared pipeline and the
    // pipelines of the cameras that have their own, with one the pipeline that camera runs
    ProcessingRecipe ScopeOneCore::processingRecipe(const QString& cameraId) const
    {
        const auto stepsOf = [this](const QString& camera)
        {
            QList<ProcessingModuleRecipe> steps;
            for (const ProcessingModuleInfo& module : processingModules(camera))
            {
                ProcessingModuleRecipe entry;
                entry.moduleId = module.id();
                entry.script = pythonScriptOf(module.id());
                entry.schemaVersion = module.descriptor().schemaVersion;
                entry.parameters = module.parameters();
                entry.enabled = module.enabled();
                steps.append(std::move(entry));
            }
            return steps;
        };
        ProcessingRecipe recipe;
        recipe.bitDepth = processingBitDepth();
        recipe.modules = stepsOf(cameraId);
        if (cameraId.trimmed().isEmpty())
        {
            for (const QString& camera : camerasWithOwnProcessingPipeline())
            {
                recipe.cameraPipelines.insert(camera, stepsOf(camera));
            }
        }
        return recipe;
    }

    // Replaces the shared pipeline, the pipelines of the cameras and the bit depth from a validated
    // recipe, all or nothing
    bool ScopeOneCore::applyProcessingRecipe(const ProcessingRecipe& recipe, QString* errorMessage)
    {
        if (errorMessage) errorMessage->clear();
        ActionRecord action(this, QStringLiteral("apply_processing_recipe"),
                            {{QStringLiteral("recipe"), processingRecipeToJson(recipe)}},
                            errorMessage);
        if (isRealTimeProcessingEnabled())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Stop real-time processing before editing the pipeline");
            return false;
        }
        if (recipe.bitDepth != ProcessingBitDepth::Bit8
            && recipe.bitDepth != ProcessingBitDepth::Bit16)
        {
            if (errorMessage) *errorMessage = QStringLiteral("Unsupported processing bit depth");
            return false;
        }
        for (const QString& camera : recipe.cameraPipelines.keys())
        {
            if (!m_cameraIds.contains(camera))
            {
                if (errorMessage)
                {
                    *errorMessage = QStringLiteral("The recipe has a pipeline for camera %1, which is not loaded")
                                        .arg(camera);
                }
                return false;
            }
        }

        QString error;

        using Modules = std::vector<std::unique_ptr<ProcessingModule>>;
        const auto build = [this, &error](const QList<ProcessingModuleRecipe>& steps, Modules& modules)
        {
            modules.reserve(static_cast<size_t>(steps.size()));
            for (const ProcessingModuleRecipe& entry : steps)
            {
                const ProcessingModuleDescriptor descriptor =
                    m_managers->processingModuleRegistry->descriptor(entry.moduleId);
                // A recipe names the scripts of its Python modules, but reading a script runs it, so a
                // recipe from a file does not add one; the user adds it with addPythonScript
                if (descriptor.id.isEmpty() && !entry.script.isEmpty())
                {
                    error = QStringLiteral("Processing module %1 comes from the Python script %2, "
                                           "which is not added; add the script first")
                                .arg(entry.moduleId, entry.script);
                    return false;
                }
                if (descriptor.id.isEmpty())
                {
                    error = QStringLiteral("Unsupported processing module: %1").arg(entry.moduleId);
                    return false;
                }
                if (entry.schemaVersion != descriptor.schemaVersion)
                {
                    error = QStringLiteral("Unsupported schema version %1 for processing module %2; expected %3")
                                .arg(entry.schemaVersion)
                                .arg(entry.moduleId)
                                .arg(descriptor.schemaVersion);
                    return false;
                }
                std::unique_ptr<ProcessingModule> module =
                    m_managers->processingModuleRegistry->create(entry.moduleId);
                if (!module)
                {
                    error = QStringLiteral("Failed to create processing module: %1").arg(entry.moduleId);
                    return false;
                }
                module->setParameters(entry.parameters);
                if (!equalCanonicalParameters(module->parameters(), entry.parameters))
                {
                    error = QStringLiteral(
                        "Processing module %1 (%2) parameters are not canonical; a key or value was ignored, clamped, converted, or normalized")
                                .arg(static_cast<qulonglong>(modules.size()))
                                .arg(module->name());
                    return false;
                }
                module->setEnabled(entry.enabled);
                modules.push_back(std::move(module));
            }
            return true;
        };

        Modules shared;
        std::vector<std::pair<QString, Modules>> cameras;
        bool built = build(recipe.modules, shared);
        for (auto it = recipe.cameraPipelines.constBegin(); built && it != recipe.cameraPipelines.constEnd(); ++it)
        {
            cameras.emplace_back(it.key(), Modules{});
            built = build(it.value(), cameras.back().second);
        }
        if (!built)
        {
            if (errorMessage) *errorMessage = error;
            return false;
        }

        ProcessingManager* manager = m_managers->processingManager;
        const auto replace = [](ProcessingPipelineDefinition& definition, Modules& modules)
        {
            while (definition.moduleCount() > 0)
            {
                definition.removeModule(definition.moduleCount() - 1);
            }
            for (auto& module : modules)
            {
                definition.addModule(std::move(module));
            }
        };
        replace(manager->definition(), shared);
        for (const QString& camera : manager->cameraDefinitionIds())
        {
            if (!recipe.cameraPipelines.contains(camera))
            {
                manager->removeCameraDefinition(camera);
            }
        }
        for (auto& [camera, modules] : cameras)
        {
            replace(manager->createCameraDefinition(camera), modules);
        }
        manager->setProcessingBitDepth(recipe.bitDepth == ProcessingBitDepth::Bit16 ? 16 : 8);
        manager->clearRuntimePipelines();
        if (!manager->anyModules())
        {
            manager->enableRealTimeProcessing(false);
        }
        emit processingModulesChanged();
        emit processingSettingsChanged();
        return action.done(true);
    }

    ProcessingResult ScopeOneCore::processFrame(const ImageFrame& frame) const
    {
        return m_managers->processingManager->processFrame(frame);
    }

    // Lists every registered processing module type
    QList<ProcessingModuleDescriptor> ScopeOneCore::availableProcessingModules() const
    {
        return m_managers->processingModuleRegistry->descriptors();
    }

    QList<ProcessingProviderDescriptor> ScopeOneCore::processingProviders() const
    {
        return m_managers->processingModuleRegistry->providers();
    }

    QStringList ScopeOneCore::addPythonScript(const QString& path, QString* errorMessage)
    {
        const QString script = QFileInfo(path).absoluteFilePath();
        ActionRecord action(this, QStringLiteral("add_python_script"), {{QStringLiteral("path"), script}}, errorMessage);
        auto& python = *m_managers->pythonProvider;
        QString error;
        const QList<internal::PythonScriptModule> modules = python.readScript(script, error);
        QStringList ids;
        for (const internal::PythonScriptModule& module : modules)
        {
            ids.append(module.descriptor.id);
        }
        // A script read again without a module that a pipeline step still uses is refused, as it left
        // the step with no script, so recipes lost it and the script could be removed under it
        if (error.isEmpty())
        {
            QStringList removed;
            for (const QString& id : python.moduleIds(script))
            {
                if (!ids.contains(id)) removed.append(id);
            }
            const QStringList dropped = usedProcessingModules(*this, removed);
            if (!dropped.isEmpty())
            {
                error = QStringLiteral("The script no longer has %1; remove its steps from the pipeline first")
                            .arg(dropped.join(QStringLiteral(", ")));
            }
        }
        if (!error.isEmpty())
        {
            ids.clear();
        }
        else
        {
            python.setScript(script, modules);
            QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
            QStringList stored = settings.value(kPythonScriptsKey).toStringList();
            if (!stored.contains(script))
            {
                stored.append(script);
                settings.setValue(kPythonScriptsKey, stored);
            }
        }
        if (errorMessage) *errorMessage = ids.isEmpty() ? QStringLiteral("%1: %2").arg(script, error) : QString();
        emit availableProcessingModulesChanged();
        action.done(!ids.isEmpty());
        return ids;
    }

    bool ScopeOneCore::removePythonScript(const QString& path, QString* errorMessage)
    {
        const QString script = QFileInfo(path).absoluteFilePath();
        ActionRecord action(this, QStringLiteral("remove_python_script"), {{QStringLiteral("path"), script}}, errorMessage);
        if (!usedProcessingModules(*this, m_managers->pythonProvider->moduleIds(script)).isEmpty())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Remove the steps of %1 from the pipeline first").arg(script);
            return false;
        }
        m_managers->pythonProvider->removeScript(script);
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        QStringList stored = settings.value(kPythonScriptsKey).toStringList();
        stored.removeAll(script);
        // QSettings writes an empty list as @Invalid(), so the key goes with the last script
        if (stored.isEmpty())
            settings.remove(kPythonScriptsKey);
        else
            settings.setValue(kPythonScriptsKey, stored);
        if (errorMessage) errorMessage->clear();
        emit availableProcessingModulesChanged();
        return action.done(true);
    }

    QStringList ScopeOneCore::pythonScripts() const
    {
        return QSettings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne")).value(kPythonScriptsKey).toStringList();
    }

    QString ScopeOneCore::pythonScriptOf(const QString& moduleId) const
    {
        return m_managers->pythonProvider->scriptOf(moduleId);
    }

    std::unique_ptr<ProcessingModule> ScopeOneCore::createProcessingModule(
        const QString& moduleId) const
    {
        return m_managers->processingModuleRegistry->create(moduleId);
    }

    std::unique_ptr<ProcessingPipeline> ScopeOneCore::createProcessingPipeline(const QString& cameraId) const
    {
        auto pipeline = std::make_unique<ProcessingPipeline>();
        for (const ProcessingModuleInfo& info : processingModules(cameraId))
        {
            std::unique_ptr<ProcessingModule> module = m_managers->processingModuleRegistry->create(info.id());
            if (!module)
            {
                continue;
            }
            module->setParameters(info.parameters());
            module->setEnabled(info.enabled());
            pipeline->addModule(std::move(module));
        }
        return pipeline;
    }

    bool ScopeOneCore::hasOwnProcessingPipeline(const QString& cameraId) const
    {
        return !cameraId.trimmed().isEmpty()
               && m_managers->processingManager->cameraDefinition(cameraId) != nullptr;
    }

    QStringList ScopeOneCore::camerasWithOwnProcessingPipeline() const
    {
        return m_managers->processingManager->cameraDefinitionIds();
    }

    // Gives a camera a pipeline of its own, which starts as a copy of the shared one, or takes it away
    bool ScopeOneCore::setOwnProcessingPipeline(const QString& cameraId, bool own)
    {
        const QString camera = cameraId.trimmed();
        ActionRecord action(this, QStringLiteral("set_own_processing_pipeline"),
                            {{QStringLiteral("cameraId"), camera}, {QStringLiteral("own"), own}});
        if (camera.isEmpty() || isRealTimeProcessingEnabled())
        {
            return false;
        }
        ProcessingManager* manager = m_managers->processingManager;
        if (own)
        {
            if (manager->cameraDefinition(camera))
            {
                action.skip();
                return true;
            }
            ProcessingPipelineDefinition& definition = manager->createCameraDefinition(camera);
            for (const ProcessingModuleInfo& info : processingModules())
            {
                std::unique_ptr<ProcessingModule> module = m_managers->processingModuleRegistry->create(info.id());
                if (!module)
                {
                    continue;
                }
                module->setParameters(info.parameters());
                module->setEnabled(info.enabled());
                definition.addModule(std::move(module));
            }
        }
        else if (!manager->removeCameraDefinition(camera))
        {
            action.skip();
            return true;
        }
        manager->clearRuntimePipelines();
        emit processingModulesChanged();
        return action.done(true);
    }

    // The pipeline that steps are changed in: the shared one for no camera, or the one of the camera.
    // None while real-time processing runs, which keeps the pipelines fixed.
    ProcessingPipelineDefinition* ScopeOneCore::editableDefinition(const QString& cameraId) const
    {
        ProcessingManager* const manager = m_managers->processingManager;
        if (manager->isRealTimeProcessingEnabled())
        {
            return nullptr;
        }
        return cameraId.trimmed().isEmpty() ? &manager->definition() : manager->cameraDefinition(cameraId);
    }

    // Export processing module descriptions for the UI
    QList<scopeone::core::ScopeOneCore::ProcessingModuleInfo> ScopeOneCore::processingModules(
        const QString& cameraId) const
    {
        QList<ProcessingModuleInfo> out;
        ProcessingPipelineDefinition& definition = m_managers->processingManager->definitionFor(
            cameraId.trimmed().isEmpty() ? QString() : cameraId);

        out.reserve(definition.moduleCount());
        definition.forEachModule([this, &out](const ProcessingModule* module)
        {
            ProcessingModuleInfo info;
            info.setId(module->id());
            info.setName(module->name());
            info.setParameters(module->parameters());
            info.setDescriptor(m_managers->processingModuleRegistry->descriptor(module->id()));
            info.setEnabled(module->isEnabled());
            out.append(std::move(info));
        });
        return out;
    }

    // Add a processing module to the editable pipeline
    bool ScopeOneCore::addProcessingModule(const QString& moduleId, const QString& cameraId)
    {
        ActionRecord action(this, QStringLiteral("add_processing_module"),
                            processingParameters(cameraId, {{QStringLiteral("kind"), moduleId}}));
        ProcessingPipelineDefinition* target = editableDefinition(cameraId);
        if (!target)
        {
            return false;
        }
        ProcessingPipelineDefinition& definition = *target;
        std::unique_ptr<ProcessingModule> module =
            m_managers->processingModuleRegistry->create(moduleId);
        if (!module) return false;

        definition.addModule(std::move(module));
        m_managers->processingManager->clearRuntimePipelines();
        emit processingModulesChanged();
        return action.done(true);
    }

    // Remove a processing module and drop stale runtime clones
    bool ScopeOneCore::removeProcessingModule(int index, const QString& cameraId)
    {
        ActionRecord action(this, QStringLiteral("remove_processing_module"),
                            processingParameters(cameraId, {{QStringLiteral("index"), index}}));
        ProcessingPipelineDefinition* target = editableDefinition(cameraId);
        if (!target)
        {
            return false;
        }
        ProcessingPipelineDefinition& definition = *target;
        if (!definition.removeModule(index))
        {
            return false;
        }
        m_managers->processingManager->clearRuntimePipelines();
        if (!m_managers->processingManager->anyModules())
        {
            setRealTimeProcessingEnabled(false);
        }
        emit processingModulesChanged();
        return action.done(true);
    }

    // Move one editable processing module and rebuild runtime pipelines
    bool ScopeOneCore::moveProcessingModule(int from, int to, const QString& cameraId)
    {
        ActionRecord action(this, QStringLiteral("move_processing_module"),
                            processingParameters(cameraId, {{QStringLiteral("from"), from}, {QStringLiteral("to"), to}}));
        ProcessingPipelineDefinition* target = editableDefinition(cameraId);
        if (!target)
        {
            return false;
        }
        ProcessingPipelineDefinition& definition = *target;
        if (!definition.moveModule(from, to))
        {
            return false;
        }
        m_managers->processingManager->clearRuntimePipelines();
        emit processingModulesChanged();
        return action.done(true);
    }

    // Enable or bypass one editable processing module
    bool ScopeOneCore::setProcessingModuleEnabled(int index, bool enabled, const QString& cameraId)
    {
        ActionRecord action(this, QStringLiteral("set_processing_module_enabled"),
                            processingParameters(cameraId, {{QStringLiteral("index"), index},
                                                            {QStringLiteral("enabled"), enabled}}));
        ProcessingPipelineDefinition* target = editableDefinition(cameraId);
        if (!target)
        {
            return false;
        }
        ProcessingPipelineDefinition& definition = *target;
        bool updated = false;
        if (!definition.withModule(index, [enabled, &updated](ProcessingModule* module)
        {
            updated = module->isEnabled() != enabled;
            module->setEnabled(enabled);
        }))
        {
            return false;
        }
        if (updated)
        {
            m_managers->processingManager->clearRuntimePipelines();
            emit processingModulesChanged();
        }
        else
        {
            action.skip();
        }
        return action.done(true);
    }

    // Update module parameters and rebuild per camera runtime modules
    bool ScopeOneCore::setProcessingModuleParameters(int index, const QVariantMap& parameters,
                                                      const QString& cameraId)
    {
        ActionRecord action(this, QStringLiteral("set_processing_module_parameters"),
                            processingParameters(cameraId, {{QStringLiteral("index"), index},
                                                            {QStringLiteral("parameters"), QJsonObject::fromVariantMap(parameters)}}),
                            nullptr, Coalesce::Replace, cameraId.trimmed() + QLatin1Char('\n') + QString::number(index));
        ProcessingPipelineDefinition* target = editableDefinition(cameraId);
        if (!target)
        {
            return false;
        }
        ProcessingPipelineDefinition& definition = *target;
        QVariantMap previous;
        QVariantMap applied;
        const bool updated = definition.withModule(index, [&](ProcessingModule* module)
        {
            previous = module->parameters();
            module->setParameters(parameters);
            applied = module->parameters();
        });
        if (!updated)
        {
            return false;
        }
        // All parameters of the module, so a later entry that replaces this one loses none
        action.setParameter(QStringLiteral("parameters"), QJsonObject::fromVariantMap(applied));
        if (applied == previous)
        {
            action.skip();
        }
        m_managers->processingManager->clearRuntimePipelines();
        emit processingModuleParametersChanged(index);
        return action.done(true);
    }

    // Reset module state when the selected module owns runtime buffers
    bool ScopeOneCore::resetProcessingModuleState(int index, const QString& cameraId)
    {
        ActionRecord action(this, QStringLiteral("reset_processing_module_state"),
                            processingParameters(cameraId, {{QStringLiteral("index"), index}}));
        ProcessingPipelineDefinition* target = editableDefinition(cameraId);
        if (!target)
        {
            return false;
        }
        ProcessingPipelineDefinition& definition = *target;
        bool resetRuntimeState = false;
        const bool found = definition.withModule(index, [&resetRuntimeState](ProcessingModule* module)
        {
            resetRuntimeState = module->resetState();
        });
        if (!found)
        {
            return false;
        }
        if (resetRuntimeState)
        {
            m_managers->processingManager->clearRuntimePipelines();
            emit processingModuleParametersChanged(index);
        }
        return action.done(true);
    }

    // Process one image without coupling the task to a UI layer
    quint64 ScopeOneCore::requestImageProcessing(const ImageFrame& frame,
                                                 const QString& sourceId)
    {
        if (!frame.isValid() || processingModules(frame.cameraId).isEmpty())
        {
            return 0;
        }

        const quint64 requestId = ++m_nextProcessingRequestId;
        auto cancelToken = std::make_shared<std::atomic_bool>(false);
        m_processingRequestCancelTokens.insert(requestId, cancelToken);
        auto pipeline = m_managers->processingManager->createRuntimeFor(frame.cameraId);
        const int bitDepth = static_cast<int>(processingBitDepth());
        auto* watcher = new QFutureWatcher<ProcessingResult>(this);
        connect(watcher, &QFutureWatcher<ProcessingResult>::finished,
                this, [this, watcher, requestId, sourceId, cancelToken]()
                {
                    ProcessingResult result = watcher->result();
                    m_processingRequestCancelTokens.remove(requestId);
                    emit imageProcessingFinished(
                        requestId,
                        sourceId,
                        cancelToken->load() ? ImageFrame{} : result.frame,
                        cancelToken->load() ? QStringLiteral("Processing canceled") : result.error);
                    watcher->deleteLater();
                });
        watcher->setFuture(QtConcurrent::run(
            m_offlineProcessingThreadPool.get(),
            [pipeline = std::move(pipeline), frame, bitDepth, cancelToken]()
            {
                if (cancelToken->load())
                {
                    return ProcessingResult(ImageFrame{}, QStringLiteral("Processing canceled"));
                }
                return pipeline->process(frame, bitDepth);
            }));
        return requestId;
    }

    // Process a complete recorded stack with one isolated stateful runtime
    quint64 ScopeOneCore::requestRecordingSessionStackProcessing(const QString& sessionId,
                                                                 const QString& cameraId)
    {
        const auto sourceSession = recordingSession(sessionId);
        const QString sourceCameraId = cameraId.trimmed();
        const qint64 frameCount = sourceSession
                                      ? sourceSession->recordedFrameCount(sourceCameraId)
                                      : 0;
        if (!sourceSession
            || sourceCameraId.isEmpty()
            || frameCount <= 0
            || frameCount > (std::numeric_limits<int>::max)()
            || processingModules(sourceCameraId).isEmpty())
        {
            return 0;
        }

        const quint64 requestId = ++m_nextProcessingRequestId;
        auto cancelToken = std::make_shared<std::atomic_bool>(false);
        m_processingRequestCancelTokens.insert(requestId, cancelToken);
        auto pipeline = m_managers->processingManager->createRuntimeFor(sourceCameraId);
        const int bitDepth = static_cast<int>(processingBitDepth());
        const ProcessingRecipe recipe = processingRecipe(sourceCameraId);
        auto* watcher = new QFutureWatcher<OfflineProcessingResult>(this);
        connect(watcher, &QFutureWatcher<OfflineProcessingResult>::finished,
                this, [this, watcher, requestId, cancelToken]()
                {
                    OfflineProcessingResult result = watcher->result();
                    m_processingRequestCancelTokens.remove(requestId);
                    result.canceled = result.canceled || cancelToken->load();
                    std::shared_ptr<RecordingSessionData> outputSession;
                    if (!result.canceled && result.errorMessage.isEmpty())
                    {
                        result.plan.experimentId = QUuid::createUuid().toString(QUuid::WithoutBraces);
                        result.plan.streamToDisk = false;
                        result.plan.saveDir.clear();
                        result.plan.baseName += QStringLiteral("_processed");
                        outputSession = createFrameSession(result.frames, result.plan);
                        if (!outputSession)
                        {
                            result.errorMessage = QStringLiteral("Failed to create processed stack");
                        }
                        else
                        {
                            outputSession->setCapturePlan(result.plan);
                        }
                    }
                    if (result.canceled)
                    {
                        result.errorMessage = QStringLiteral("Processing canceled");
                    }
                    emit stackProcessingFinished(requestId, outputSession, result.errorMessage);
                    watcher->deleteLater();
                });
        watcher->setFuture(QtConcurrent::run(
            m_offlineProcessingThreadPool.get(),
            [this, requestId, sourceSession, sourceCameraId, frameCount, bitDepth, recipe,
             pipeline = std::move(pipeline), cancelToken]()
            {
                OfflineProcessingResult result;
                result.plan = sourceSession->capturePlan();
                result.plan.cameraIds = {sourceCameraId};
                result.plan.processing = recipe;
                result.frames.reserve(static_cast<qsizetype>(frameCount));
                QElapsedTimer progressTimer;
                progressTimer.start();
                for (int index = 0; index < static_cast<int>(frameCount); ++index)
                {
                    if (cancelToken->load())
                    {
                        result.canceled = true;
                        break;
                    }
                    const ImageFrame frame = sourceSession->imageFrameAt(sourceCameraId, index);
                    if (!frame.isValid())
                    {
                        result.errorMessage = QStringLiteral("Failed to read stack frame %1")
                                                  .arg(index + 1);
                        break;
                    }
                    ProcessingResult processed = pipeline->process(frame, bitDepth);
                    if (!processed.succeeded())
                    {
                        result.errorMessage = processed.error;
                        break;
                    }
                    result.frames.append(std::move(processed.frame));
                    if (progressTimer.elapsed() >= 100 || index + 1 == frameCount)
                    {
                        const qint64 completed = index + 1;
                        QMetaObject::invokeMethod(this, [this, requestId, completed, frameCount]()
                        {
                            emit stackProcessingProgress(requestId, completed, frameCount);
                        });
                        progressTimer.restart();
                    }
                }
                return result;
            }));
        return requestId;
    }

    // Process a static layer image stack with an isolated runtime
    quint64 ScopeOneCore::requestLayerStackProcessing(const QString& layerKey)
    {
        const QString sourceId = sourceIdFromLayerKey(layerKey);
        if (sourceId.isEmpty() || !m_layerStacks.contains(sourceId) || processingModules(sourceId).isEmpty())
        {
            return 0;
        }

        const auto inputSlices = m_layerStacks.value(sourceId);
        const qsizetype frameCount = static_cast<qsizetype>(inputSlices.size());
        if (frameCount <= 0)
        {
            return 0;
        }

        QString cleanSourceId = sourceId;
        if (cleanSourceId.startsWith(QStringLiteral("processed:")))
        {
            cleanSourceId = cleanSourceId.mid(10);
        }
        const QString outputSourceId = QStringLiteral("processed:%1").arg(cleanSourceId);
        const QString outputLayerKey = staticLayerKey(outputSourceId);

        DocumentLayer layer;
        QString baseName;
        if (m_imageSceneModel->findLayer(layerKey, layer) && !layer.name.isEmpty())
        {
            baseName = layer.name;
        }
        else
        {
            baseName = sourceId;
        }
        const QString displayName = baseName.startsWith(QStringLiteral("Processed: "))
                                        ? baseName
                                        : QStringLiteral("Processed: %1").arg(baseName);

        const quint64 requestId = ++m_nextProcessingRequestId;
        auto cancelToken = std::make_shared<std::atomic_bool>(false);
        m_processingRequestCancelTokens.insert(requestId, cancelToken);
        auto pipeline = m_managers->processingManager->createRuntimeFor(sourceId);
        const int bitDepth = static_cast<int>(processingBitDepth());

        struct LayerStackProcessingResult
        {
            std::vector<ImageFrame> frames;
            QString errorMessage;
            bool canceled{false};
        };

        auto* watcher = new QFutureWatcher<LayerStackProcessingResult>(this);
        connect(watcher, &QFutureWatcher<LayerStackProcessingResult>::finished,
                this, [this, watcher, requestId, outputSourceId, outputLayerKey, displayName, cancelToken]()
                {
                    LayerStackProcessingResult result = watcher->result();
                    m_processingRequestCancelTokens.remove(requestId);
                    result.canceled = result.canceled || cancelToken->load();
                    if (!result.canceled && result.errorMessage.isEmpty() && !result.frames.empty())
                    {
                        m_layerStacks.insert(outputSourceId, std::move(result.frames));
                        publishStaticFrame(outputSourceId, m_layerStacks[outputSourceId].front(), displayName);
                    }
                    if (result.canceled)
                    {
                        result.errorMessage = QStringLiteral("Processing canceled");
                    }
                    emit layerStackProcessingFinished(requestId, outputLayerKey, result.errorMessage);
                    watcher->deleteLater();
                });

        watcher->setFuture(QtConcurrent::run(
            m_offlineProcessingThreadPool.get(),
            [this, requestId, inputSlices, outputSourceId, frameCount, bitDepth, pipeline = std::move(pipeline), cancelToken]()
            {
                LayerStackProcessingResult result;
                result.frames.reserve(static_cast<size_t>(frameCount));
                QElapsedTimer progressTimer;
                progressTimer.start();
                for (qsizetype index = 0; index < frameCount; ++index)
                {
                    if (cancelToken->load())
                    {
                        result.canceled = true;
                        break;
                    }
                    const ImageFrame& frame = inputSlices[static_cast<size_t>(index)];
                    if (!frame.isValid())
                    {
                        result.errorMessage = QStringLiteral("Failed to read stack frame %1").arg(index + 1);
                        break;
                    }
                    ProcessingResult processed = pipeline->process(frame, bitDepth);
                    if (!processed.succeeded())
                    {
                        result.errorMessage = processed.error;
                        break;
                    }
                    processed.frame.cameraId = outputSourceId;
                    result.frames.push_back(std::move(processed.frame));
                    if (progressTimer.elapsed() >= 100 || index + 1 == frameCount)
                    {
                        const qint64 completed = index + 1;
                        QMetaObject::invokeMethod(this, [this, requestId, completed, frameCount]()
                        {
                            emit stackProcessingProgress(requestId, completed, frameCount);
                        });
                        progressTimer.restart();
                    }
                }
                return result;
            }));
        return requestId;
    }

    bool ScopeOneCore::cancelProcessingRequest(quint64 requestId)
    {
        const auto token = m_processingRequestCancelTokens.value(requestId);
        if (!token)
        {
            return false;
        }
        token->store(true);
        return true;
    }

    void ScopeOneCore::setHooks(const QList<HookPoint>& points, int timeoutMs)
    {
        Managers::HookState& hooks = m_managers->hooks;
        {
            QMutexLocker locker(&hooks.mutex);
            hooks.beforeEvent = points.contains(HookPoint::BeforeEvent);
            hooks.afterEvent = points.contains(HookPoint::AfterEvent);
            hooks.timeoutMs = timeoutMs;
            // A waiting event continues unchanged
            hooks.waitingId = 0;
            hooks.replied.wakeAll();
        }
        if (points.isEmpty())
        {
            m_managers->recordingManager->setMdaHook({});
            return;
        }
        m_managers->recordingManager->setMdaHook(
            [this](HookPoint point, const internal::MDAOutput& output, const std::function<bool()>& canceled)
            {
                Managers::HookState& hooks = m_managers->hooks;
                QMutexLocker locker(&hooks.mutex);
                if (!(point == HookPoint::BeforeEvent ? hooks.beforeEvent : hooks.afterEvent))
                {
                    return HookReply{};
                }
                const AcquisitionEvent& event = output.event;
                QVariantMap eventData{
                    {QStringLiteral("sequenceIndex"), event.sequenceIndex},
                    {QStringLiteral("burstIndex"), event.burstIndex},
                    {QStringLiteral("timeIndex"), event.timeIndex},
                    {QStringLiteral("positionIndex"), event.positionIndex},
                    {QStringLiteral("zIndex"), event.zIndex},
                    {QStringLiteral("channelIndex"), event.channelIndex},
                    {QStringLiteral("channelGroup"), event.channelGroup},
                    {QStringLiteral("channelPreset"), event.channelPreset},
                    {QStringLiteral("hasXY"), event.hasXY},
                    {QStringLiteral("x"), event.x},
                    {QStringLiteral("y"), event.y},
                    {QStringLiteral("hasZ"), event.hasZ},
                    {QStringLiteral("z"), event.z},
                    {QStringLiteral("exposureMs"), event.exposureMs},
                    {QStringLiteral("cameraIds"), event.cameraIds}
                };
                QVariantMap data{{QStringLiteral("event"), eventData}};
                if (point == HookPoint::AfterEvent)
                {
                    // The recording numbers the frames itself, after this hook, so a frame is found
                    // in the session by the sequenceIndex of its event, not by a frame index
                    QVariantList frames;
                    for (auto it = output.frames.cbegin(); it != output.frames.cend(); ++it)
                    {
                        frames.append(QVariantMap{
                            {QStringLiteral("cameraId"), it.key()},
                            {QStringLiteral("timestampNs"), it.value().timestampNs},
                            {QStringLiteral("width"), it.value().width},
                            {QStringLiteral("height"), it.value().height}
                        });
                    }
                    data.insert(QStringLiteral("frames"), frames);
                }
                const quint64 hookId = ++hooks.nextId;
                hooks.waitingId = hookId;
                hooks.reply.reset();
                const QDeadlineTimer deadline(hooks.timeoutMs);
                // Emitted unlocked, as a receiver connected directly that replies at once locked the
                // mutex this thread held and hung the experiment
                locker.unlock();
                emit hookRequested(hookId, hookPointName(point), data);
                locker.relock();
                // Waits in short steps so that a cancel is seen, as the wait for the event start does
                while (hooks.waitingId == hookId && !hooks.reply && !deadline.hasExpired() && !canceled())
                {
                    hooks.replied.wait(&hooks.mutex, QDeadlineTimer((std::min<qint64>)(5, deadline.remainingTime())));
                }
                if (hooks.waitingId == hookId && !hooks.reply && deadline.hasExpired())
                {
                    qWarning().noquote() << QStringLiteral("Hook %1 got no reply in %2 ms, the event continues")
                                                .arg(hookId)
                                                .arg(hooks.timeoutMs);
                }
                hooks.waitingId = 0;
                return std::exchange(hooks.reply, std::nullopt).value_or(HookReply{});
            });
    }

    QList<ScopeOneCore::HookPoint> ScopeOneCore::hooks() const
    {
        Managers::HookState& hooks = m_managers->hooks;
        QMutexLocker locker(&hooks.mutex);
        QList<HookPoint> points;
        if (hooks.beforeEvent) points.append(HookPoint::BeforeEvent);
        if (hooks.afterEvent) points.append(HookPoint::AfterEvent);
        return points;
    }

    int ScopeOneCore::hookTimeoutMs() const
    {
        Managers::HookState& hooks = m_managers->hooks;
        QMutexLocker locker(&hooks.mutex);
        return hooks.timeoutMs;
    }

    bool ScopeOneCore::replyHook(quint64 hookId, const HookReply& reply)
    {
        Managers::HookState& hooks = m_managers->hooks;
        QMutexLocker locker(&hooks.mutex);
        if (hookId == 0 || hooks.waitingId != hookId || hooks.reply)
        {
            return false;
        }
        hooks.reply = reply;
        hooks.replied.wakeAll();
        return true;
    }

    bool ScopeOneCore::setTriggers(const QList<Trigger>& triggers, QString* errorMessage)
    {
        for (qsizetype index = 0; index < triggers.size(); ++index)
        {
            const Trigger& trigger = triggers.at(index);
            QString error;
            if (trigger.measurement.isEmpty())
            {
                error = QStringLiteral("names no measurement");
            }
            else if (!trigger.cameraId.isEmpty() && !m_cameraIds.contains(trigger.cameraId))
            {
                error = QStringLiteral("names unknown camera %1").arg(trigger.cameraId);
            }
            else if (!std::isfinite(trigger.threshold) || !std::isfinite(trigger.cooldownMs)
                     || trigger.cooldownMs < 0.0)
            {
                error = QStringLiteral("needs a finite threshold and cooldown");
            }
            else if (trigger.action == Trigger::Action::Record && trigger.frames < 1)
            {
                error = QStringLiteral("records no frames");
            }
            else if (trigger.preTriggerFrames < 0
                     || (trigger.preTriggerFrames > 0 && trigger.action != Trigger::Action::Record))
            {
                error = QStringLiteral("takes preTriggerFrames only with record, and not below 0");
            }
            else if (trigger.action == Trigger::Action::ApplyPreset
                     && !availableConfigs(trigger.group).contains(trigger.preset))
            {
                error = QStringLiteral("names unknown preset %1 of group %2").arg(trigger.preset, trigger.group);
            }
            if (!error.isEmpty())
            {
                if (errorMessage) *errorMessage = QStringLiteral("Trigger %1 %2").arg(index).arg(error);
                return false;
            }
        }
        // Each camera keeps as many frames as its largest pre-trigger count asks for. The memory
        // they take is checked here against the memory recordings may hold for writing, at the
        // current frame size, and too much refuses the triggers instead of keeping fewer frames.
        QHash<QString, int> frameCounts;
        QHash<QString, int> countingTrigger;
        for (qsizetype index = 0; index < triggers.size(); ++index)
        {
            const Trigger& trigger = triggers.at(index);
            if (trigger.preTriggerFrames <= 0)
            {
                continue;
            }
            for (const QString& cameraId : trigger.cameraId.isEmpty() ? m_cameraIds : QStringList{trigger.cameraId})
            {
                if (trigger.preTriggerFrames > frameCounts.value(cameraId))
                {
                    frameCounts.insert(cameraId, trigger.preTriggerFrames);
                    countingTrigger.insert(cameraId, static_cast<int>(index));
                }
            }
        }
        QHash<QString, qint64> byteLimits;
        qint64 totalBytes = 0;
        for (auto it = frameCounts.cbegin(); it != frameCounts.cend(); ++it)
        {
            const ImageFrame latest = graphFrame(rawLayerKey(it.key()));
            qint64 frameBytes = latest.isValid() ? latest.payloadByteCount() : 0;
            int x = 0, y = 0, width = 0, height = 0;
            if (frameBytes <= 0 && m_managers->hardwareRuntime->getROI(it.key(), x, y, width, height))
            {
                // Before the camera has shown a frame, its ROI at two bytes a pixel
                frameBytes = static_cast<qint64>(width) * height * 2;
            }
            if (frameBytes <= 0)
            {
                if (errorMessage)
                {
                    *errorMessage = QStringLiteral("The frame size of %1 is not known for its pre-trigger frames; "
                                                   "start its preview first")
                                        .arg(it.key());
                }
                return false;
            }
            byteLimits.insert(it.key(), frameBytes * it.value());
            totalBytes += frameBytes * it.value();
        }
        if (totalBytes > recordingMaxPendingWriteBytes())
        {
            QStringList needs;
            for (auto it = byteLimits.cbegin(); it != byteLimits.cend(); ++it)
            {
                needs.append(QStringLiteral("trigger %1 needs %2 MiB for %3")
                                 .arg(countingTrigger.value(it.key()))
                                 .arg(it.value() / (1024 * 1024))
                                 .arg(it.key()));
            }
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("The pre-trigger frames need %1 MiB, more than the %2 MiB recordings "
                                               "may hold: %3")
                                    .arg(totalBytes / (1024 * 1024))
                                    .arg(recordingMaxPendingWriteBytes() / (1024 * 1024))
                                    .arg(needs.join(QStringLiteral(", ")));
            }
            return false;
        }
        // A camera that cannot deliver every frame would fill its buffer with the sparse
        // preview frames, and the recording would fail on the first gap after them
        if (!m_managers->hardwareRuntime->setPreTriggerFrames(frameCounts, byteLimits))
        {
            m_managers->hardwareRuntime->setPreTriggerFrames(m_preTriggerFrameCounts, m_preTriggerByteLimits);
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("The cameras cannot deliver every frame for the pre-trigger frames");
            }
            return false;
        }
        m_preTriggerFrameCounts = frameCounts;
        m_preTriggerByteLimits = byteLimits;
        m_triggers = triggers;
        ++m_triggerGeneration;
        m_triggerFiredMs = QList<qint64>(triggers.size(), -1);
        if (!m_triggerClock.isValid())
        {
            m_triggerClock.start();
        }
        return true;
    }

    // Passes the measurements on and fires the triggers they cross
    void ScopeOneCore::handleMeasurements(const QString& cameraId,
                                          const QString& moduleId,
                                          qint64 frameIndex,
                                          const QVariantList& measurements)
    {
        emit measurementsReady(cameraId, moduleId, frameIndex, measurements);
        // The event loop of a running action delivered the next measurements here, and a trigger
        // without cooldown started its action again inside itself
        // A halt holds the triggers too, which otherwise recorded or switched the light on again
        if (m_triggers.isEmpty() || m_runningTrigger || !m_haltReason.isEmpty())
        {
            return;
        }
        // An action can run events that replace the triggers, so the loop works on a copy
        const QList<Trigger> triggers = m_triggers;
        const quint64 generation = m_triggerGeneration;
        for (qsizetype index = 0; index < triggers.size(); ++index)
        {
            const Trigger& trigger = triggers.at(index);
            // A record trigger fired on every frame of the recording it started, each time failing
            // as another acquisition was running, so it waits until the acquisition ends
            if (trigger.action == Trigger::Action::Record
                && (isRecording() || !m_managers->activeExperimentId.isEmpty() || isStageMosaicRunning()
                    || isSkillRunning()))
            {
                continue;
            }
            const qint64 firedMs = m_triggerFiredMs.at(index);
            if ((!trigger.cameraId.isEmpty() && trigger.cameraId != cameraId)
                || (firedMs >= 0 && m_triggerClock.elapsed() - firedMs < trigger.cooldownMs))
            {
                continue;
            }
            for (const QVariant& value : measurements)
            {
                QVariantMap measurement = value.toMap();
                if (measurement.value(QStringLiteral("name")).toString() != trigger.measurement)
                {
                    continue;
                }
                // A measurement without a number read as 0 and fired the below triggers
                bool numeric = false;
                const double reading = measurement.value(QStringLiteral("value")).toDouble(&numeric);
                if (!numeric || !std::isfinite(reading))
                {
                    continue;
                }
                if (trigger.compare == Trigger::Compare::Above ? reading <= trigger.threshold
                                                               : reading >= trigger.threshold)
                {
                    continue;
                }
                m_triggerFiredMs[index] = m_triggerClock.elapsed();
                measurement.insert(QStringLiteral("cameraId"), cameraId);
                measurement.insert(QStringLiteral("moduleId"), moduleId);
                measurement.insert(QStringLiteral("frameIndex"), frameIndex);
                QString error;
                m_runningTrigger = true;
                const bool success = runTrigger(trigger, cameraId, &error);
                m_runningTrigger = false;
                QJsonObject parameters;
                parameters.insert(QStringLiteral("index"), static_cast<int>(index));
                parameters.insert(QStringLiteral("measurement"), QJsonObject::fromVariantMap(measurement));
                parameters.insert(QStringLiteral("compare"), trigger.compare == Trigger::Compare::Above
                                                                 ? QStringLiteral("above")
                                                                 : QStringLiteral("below"));
                parameters.insert(QStringLiteral("threshold"), trigger.threshold);
                if (trigger.action == Trigger::Action::Record)
                {
                    parameters.insert(QStringLiteral("frames"), trigger.frames);
                    parameters.insert(QStringLiteral("preTriggerFrames"), trigger.preTriggerFrames);
                }
                else if (trigger.action == Trigger::Action::ApplyPreset)
                {
                    parameters.insert(QStringLiteral("group"), trigger.group);
                    parameters.insert(QStringLiteral("preset"), trigger.preset);
                }
                logAction(QStringLiteral("trigger"), triggerActionName(trigger.action), parameters, success, error);
                // One multi-argument arg, as chained calls filled a %N inside the measurement name or
                // the camera id with the arguments after it
                const QString line = QStringLiteral("Trigger %1 fired: %2 %3 %4 %5 (%6, frame %7), %8")
                                         .arg(QString::number(index),
                                              trigger.measurement,
                                              QString::number(measurement.value(QStringLiteral("value")).toDouble()),
                                              parameters.value(QStringLiteral("compare")).toString(),
                                              QString::number(trigger.threshold),
                                              cameraId,
                                              QString::number(frameIndex),
                                              triggerActionName(trigger.action));
                if (success)
                {
                    qInfo().noquote() << line;
                }
                else
                {
                    qWarning().noquote() << line + QStringLiteral(" failed: ") + error;
                }
                emit triggerFired(static_cast<int>(index), measurement, triggerActionName(trigger.action),
                                  success, error);
                // A device call of the action spins an event loop that can run set_triggers, after
                // which the copy and its indexes no longer match m_triggerFiredMs
                // A halt in the action fired the triggers after it all the same
                if (m_triggerGeneration != generation || !m_haltReason.isEmpty())
                {
                    return;
                }
                break;
            }
        }
    }

    bool ScopeOneCore::runTrigger(const Trigger& trigger, const QString& cameraId, QString* errorMessage)
    {
        // The trigger logs itself after the action
        const ActionScope scope;
        switch (trigger.action)
        {
        case Trigger::Action::Record:
        {
            // The plan of the Local API record request with the frame count of the trigger
            ExperimentDocument document;
            ExperimentPlan& plan = document.plan;
            plan.experimentId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            plan.cameraIds = {cameraId};
            plan.format = RecordingFormat::OmeTiff;
            plan.streamToDisk = false;
            // The buffered frames count toward the recording. A buffer that holds fewer
            // of them yet, just after the triggers were set, leaves more frames after it.
            plan.framesPerBurst = trigger.frames + trigger.preTriggerFrames;
            plan.burstMode = false;
            plan.targetBursts = 1;
            plan.enableCompression = false;
            plan.processing = processingRecipe();
            m_managers->recordingManager->setNextPreTriggerFrames(trigger.preTriggerFrames);
            const bool started = startExperiment(document, errorMessage);
            m_managers->recordingManager->setNextPreTriggerFrames(0);
            return started;
        }
        case Trigger::Action::ApplyPreset:
            return setConfig(trigger.group, trigger.preset, errorMessage);
        case Trigger::Action::StopPreview:
            if (!stopPreview(cameraId, errorMessage))
            {
                if (errorMessage && errorMessage->isEmpty()) *errorMessage = QStringLiteral("Failed to stop preview");
                return false;
            }
            return true;
        }
        return false;
    }

    namespace
    {
        // The wall time of an action log entry, read from the same clock as its timestampNs
        QDateTime actionTime(quint64 timestampNs)
        {
            return QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(timestampNs / 1000000ull), QTimeZone::UTC);
        }
    }

    void ScopeOneCore::logAction(const QString& origin,
                                 const QString& operation,
                                 const QJsonObject& parameters,
                                 bool success,
                                 const QString& error,
                                 bool fileOnly)
    {
        const quint64 now = timestampNs();
        const ActionLogEntry entry{actionTime(now), origin, operation, parameters, success, error, now};
        const QMutexLocker locker(&m_actionLogMutex);
        if (fileOnly)
        {
            writeActionFileLocked(entry);
            return;
        }
        appendActionLocked(entry);
    }

    void ScopeOneCore::recordAction(const QString& operation,
                                    const QJsonObject& parameters,
                                    bool success,
                                    const QString& error,
                                    Coalesce coalesce,
                                    const QString& target)
    {
        const quint64 nowNs = timestampNs();
        const QDateTime now = actionTime(nowNs);
        const QString key = coalesce == Coalesce::None || !success
                                ? QString()
                                : operation + QLatin1Char('\n') + target;
        const QMutexLocker locker(&m_actionLogMutex);
        // The file keeps each step of a drag or a jog, which the list joins into one entry
        const ActionLogEntry entry{now, QStringLiteral("gui"), operation, parameters, success, error, nowNs};
        if (!key.isEmpty() && key == m_coalesceKey && m_coalesceCount == m_actionLogCount
            && !m_actionLog.isEmpty() && m_actionLog.last().time.msecsTo(now) < 1000)
        {
            ActionLogEntry& last = m_actionLog.last();
            if (coalesce == Coalesce::Sum)
            {
                // The steps add up, and the position after them is that of the last
                for (auto it = parameters.constBegin(); it != parameters.constEnd(); ++it)
                {
                    last.parameters.insert(it.key(), it.value().isDouble()
                                                         ? QJsonValue(last.parameters.value(it.key()).toDouble()
                                                                      + it.value().toDouble())
                                                         : it.value());
                }
            }
            else
            {
                last.parameters = parameters;
            }
            last.time = now;
            last.timestampNs = nowNs;
            writeActionFileLocked(entry);
            return;
        }
        appendActionLocked(entry);
        m_coalesceKey = key;
        m_coalesceCount = m_actionLogCount;
    }

    void ScopeOneCore::writeActionFileLocked(const ActionLogEntry& entry)
    {
        if (m_actionFile)
        {
            m_actionFile->write(QJsonDocument(actionLogEntryToJson(entry)).toJson(QJsonDocument::Compact) + '\n');
            m_actionFile->flush();
        }
    }

    void ScopeOneCore::appendActionLocked(ActionLogEntry entry)
    {
        writeActionFileLocked(entry);
        m_actionLog.append(std::move(entry));
        ++m_actionLogCount;
        if (m_actionLog.size() > kActionLogSize)
        {
            m_actionLog.removeFirst();
        }
    }

    QList<ScopeOneCore::ActionLogEntry> ScopeOneCore::actionLog(const QDateTime& since) const
    {
        const QMutexLocker locker(&m_actionLogMutex);
        if (!since.isValid())
        {
            return m_actionLog;
        }
        // Filtered entry by entry, as the wall clock can step back and leave the log out of time
        // order, where a binary search returned a wrong tail
        QList<ActionLogEntry> entries;
        std::copy_if(m_actionLog.cbegin(), m_actionLog.cend(), std::back_inserter(entries),
                     [&since](const ActionLogEntry& entry) { return entry.time >= since; });
        return entries;
    }

    QJsonObject ScopeOneCore::actionLogEntryToJson(const ActionLogEntry& entry)
    {
        QJsonObject object;
        object.insert(QStringLiteral("time"), entry.time.toString(Qt::ISODateWithMs));
        object.insert(QStringLiteral("timestampNs"), QString::number(entry.timestampNs));
        object.insert(QStringLiteral("origin"), entry.origin);
        object.insert(QStringLiteral("operation"), entry.operation);
        object.insert(QStringLiteral("parameters"), entry.parameters);
        object.insert(QStringLiteral("success"), entry.success);
        object.insert(QStringLiteral("error"), entry.error);
        return object;
    }

    void ScopeOneCore::setRecordingMaxPendingWriteBytes(qint64 bytes)
    {
        m_managers->recordingManager->setRecordedMaxBytes(bytes);
        m_managers->recordingWriterStatus.setMaxPendingWriteBytes(
            m_managers->recordingManager->recordedMaxBytes());
        emit recordingWriterStatusChanged(m_managers->recordingWriterStatus);
    }

    qint64 ScopeOneCore::recordingMaxPendingWriteBytes() const
    {
        return m_managers->recordingManager->recordedMaxBytes();
    }

    // Return the latest recording progress snapshot
    ScopeOneCore::RecordingProgress ScopeOneCore::recordingProgress() const
    {
        return m_managers->recordingProgress;
    }

    // Return the latest recording writer snapshot
    ScopeOneCore::RecordingWriterStatus ScopeOneCore::recordingWriterStatus() const
    {
        return m_managers->recordingWriterStatus;
    }

    // Start recording and suspend preview during MDA motion
    // startExperiment has validated the plan and checked that nothing else runs
    bool ScopeOneCore::startRecording(const ExperimentPlan& plan, QString* errorMessage)
    {
        ExperimentPlan planSnapshot = plan;
        m_managers->recordingProgress = RecordingProgress{};
        m_managers->recordingWriterStatus.reset(recordingMaxPendingWriteBytes());
        emit recordingWriterStatusChanged(m_managers->recordingWriterStatus);
        planSnapshot.pixelSizeUm = planSnapshot.cameraIds.size() == 1
                                       ? cameraPixelSizeUm(planSnapshot.cameraIds.first())
                                       : 0.0;
        if (!checkPlanLimits(planSnapshot, errorMessage))
        {
            return false;
        }

        const bool useMda = planNeedsMdaEvents(planSnapshot, !hooks().isEmpty());
        QStringList suspendedPreviewIds;
        if (useMda)
        {
            const QStringList runningPreviewIds = runningPreviewCameraIds();
            for (const QString& cameraId : planSnapshot.cameraIds)
            {
                if (runningPreviewIds.contains(cameraId))
                {
                    suspendedPreviewIds.append(cameraId);
                    stopPreview(cameraId);
                }
            }
        }

        if (planSnapshot.metadataFileName.trimmed().isEmpty())
        {
            planSnapshot.metadataFileName = recordingMetadataFileName(planSnapshot.baseName);
        }
        planSnapshot.configPath = m_loadedConfigPath;
        planSnapshot.configSha256 = m_loadedConfigSha256;
        const QJsonObject deviceProperties = buildDevicePropertyMetadata(*this);

        ExperimentDocument runningDocument;
        runningDocument.plan = planSnapshot;
        runningDocument.runState = ExperimentRunState::Running;
        runningDocument.startedTimestampNs =
            timestampNs();
        m_managers->activeExperimentId = planSnapshot.experimentId;
        m_managers->experimentCancelRequested = false;
        m_managers->experiments.insert(planSnapshot.experimentId, runningDocument);

        QMetaObject::Connection restorePreviewConnection;
        if (!suspendedPreviewIds.isEmpty())
        {
            restorePreviewConnection = connect(
                m_managers->recordingManager,
                &RecordingManager::recordingStopped,
                this,
                [this, suspendedPreviewIds, run = m_managers->hardwareRuntime->currentRun()](
                    const std::shared_ptr<RecordingSessionData>&)
                {
                    // Part of the recording, not an operation of its own
                    const ActionScope scope;
                    // The end of an experiment halted during it started the previews again, also when
                    // the operator had reset the halt before the recording was written
                    const HardwareRuntime::RunContext runContext(run);
                    if (m_managers->hardwareRuntime->runHalted())
                    {
                        return;
                    }
                    for (const QString& cameraId : suspendedPreviewIds)
                    {
                        startPreview(cameraId);
                    }
                },
                Qt::SingleShotConnection);
        }

        const bool started = m_managers->recordingManager->start(planSnapshot,
                                                                  planSnapshot.cameraIds,
                                                                  deviceProperties,
                                                                  cameraPixelSizesUm(planSnapshot.cameraIds),
                                                                  cameraSettings(planSnapshot.cameraIds, deviceProperties));
        if (!started)
        {
            if (restorePreviewConnection)
            {
                disconnect(restorePreviewConnection);
            }
            for (const QString& cameraId : suspendedPreviewIds)
            {
                startPreview(cameraId);
            }
            m_managers->experiments.remove(planSnapshot.experimentId);
            m_managers->activeExperimentId.clear();
            m_managers->experimentCancelRequested = false;
            return false;
        }
        return true;
    }

    void ScopeOneCore::stopRecording()
    {
        ActionRecord action(this, QStringLiteral("stop_recording"), {});
        if (!isRecording())
        {
            action.skip();
        }
        m_managers->recordingManager->stop();
        action.done(true);
    }

    bool ScopeOneCore::isRecording() const
    {
        return m_managers->recordingManager->isRecording();
    }

    // Rejects a plan that asks for hardware the loaded configuration does not have, before
    // anything moves
    bool ScopeOneCore::checkPlanHardware(const ExperimentPlan& plan, QString* errorMessage) const
    {
        const auto fail = [errorMessage](const QString& message)
        {
            if (errorMessage) *errorMessage = message;
            return false;
        };
        if (!plan.channels.empty())
        {
            const QStringList groups = availableConfigGroups();
            for (const ChannelSetting& channel : plan.channels)
            {
                const QString group = channelGroupOf(plan, channel);
                if (!groups.contains(group))
                {
                    return fail(QStringLiteral("Channel group '%1' is not in the loaded configuration").arg(group));
                }
                if (!availableConfigs(group).contains(channel.preset))
                {
                    return fail(QStringLiteral("Channel preset '%1' is not in group '%2'").arg(channel.preset, group));
                }
            }
        }
        if (plan.autofocus)
        {
            if (!m_managers->hardwareRuntime->hasAutofocus())
            {
                return fail(QStringLiteral("Autofocus is enabled but no autofocus device is selected"));
            }
        }
        return checkPlanLimits(plan, errorMessage);
    }

    bool ScopeOneCore::startExperiment(const ExperimentDocument& document,
                                       QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("start_experiment"),
                            {{QStringLiteral("document"), experimentDocumentToJson(document)}}, errorMessage);
        if (hardwareBusy(errorMessage))
        {
            return false;
        }
        if (!validateExperimentDocument(document, errorMessage))
        {
            return false;
        }
        if (document.runState != ExperimentRunState::Draft)
        {
            if (errorMessage) *errorMessage = QStringLiteral("Only a Draft experiment can be started");
            return false;
        }

        const QString experimentId = document.plan.experimentId.trimmed();
        if (isRecording()
            || !m_managers->activeExperimentId.isEmpty()
            || isStageMosaicRunning()
            || isSkillRunning())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Another acquisition is already running");
            return false;
        }
        if (m_managers->experiments.contains(experimentId))
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("Experiment ID already exists: %1").arg(experimentId);
            }
            return false;
        }

        for (const QString& cameraId : document.plan.cameraIds)
        {
            if (!m_cameraIds.contains(cameraId))
            {
                if (errorMessage)
                {
                    *errorMessage = QStringLiteral("Experiment camera is not available: %1").arg(cameraId);
                }
                return false;
            }
        }
        if (!document.plan.configSha256.isEmpty()
            && document.plan.configSha256 != m_loadedConfigSha256)
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral(
                    "Experiment configuration hash does not match the loaded configuration");
            }
            return false;
        }
        if (!checkPlanHardware(document.plan, errorMessage))
        {
            return false;
        }
        if (!processingRecipesEqual(processingRecipe(), document.plan.processing)
            && !applyProcessingRecipe(document.plan.processing, errorMessage))
        {
            return false;
        }

        QStringList startedPreviewCameraIds;
        const bool useMda = planNeedsMdaEvents(document.plan, !hooks().isEmpty());
        if (!useMda)
        {
            // A recording took the frames of a running preview, and the frames already on their way
            // from the driver were taken before it started, for example before a stage move. As
            // Micro-Manager stops live mode for an acquisition, the camera starts again, unless the
            // recording asks for pre-trigger frames, which come from the running preview.
            const bool preTrigger = m_managers->recordingManager->nextPreTriggerFrames() > 0;
            const QStringList runningCameraIds = runningPreviewCameraIds();
            for (const QString& cameraId : document.plan.cameraIds)
            {
                if (runningCameraIds.contains(cameraId))
                {
                    if (!preTrigger && !(stopPreview(cameraId) && startPreview(cameraId)))
                    {
                        if (errorMessage)
                        {
                            *errorMessage = QStringLiteral("Failed to restart preview for %1").arg(cameraId);
                        }
                        return false;
                    }
                    continue;
                }
                if (!startPreview(cameraId))
                {
                    for (const QString& startedCameraId : startedPreviewCameraIds)
                    {
                        stopPreview(startedCameraId);
                    }
                    if (errorMessage)
                    {
                        *errorMessage = QStringLiteral("Failed to start preview for %1").arg(cameraId);
                    }
                    return false;
                }
                startedPreviewCameraIds.append(cameraId);
            }
        }

        m_managers->experimentStartedPreviewCameraIds = startedPreviewCameraIds;
        if (!startRecording(document.plan, errorMessage))
        {
            for (const QString& cameraId : startedPreviewCameraIds)
            {
                stopPreview(cameraId);
            }
            m_managers->experimentStartedPreviewCameraIds.clear();
            if (errorMessage && errorMessage->isEmpty())
            {
                *errorMessage = useMda
                                    ? QStringLiteral("Failed to start MDA experiment")
                                    : QStringLiteral("Failed to start preview-frame experiment");
            }
            return false;
        }

        ExperimentDocument runningDocument = document;
        const auto registered = m_managers->experiments.constFind(experimentId);
        if (registered != m_managers->experiments.constEnd())
        {
            runningDocument.plan = registered->plan;
            runningDocument.startedTimestampNs = registered->startedTimestampNs;
        }
        runningDocument.runState = ExperimentRunState::Running;
        runningDocument.completedTimestampNs = 0;
        runningDocument.errorMessage.clear();
        runningDocument.events.clear();
        runningDocument.output = RecordingOutputManifest{};
        runningDocument.software = SoftwareSnapshot{};
        runningDocument.deviceProperties = QJsonObject{};
        m_managers->experiments.insert(experimentId, runningDocument);
        m_imageSceneModel->setDocument(runningDocument);
        return action.done(true);
    }

    bool ScopeOneCore::cancelExperiment(const QString& experimentId,
                                        QString* errorMessage)
    {
        const QString id = experimentId.trimmed();
        ActionRecord action(this, QStringLiteral("cancel_experiment"), {{QStringLiteral("experimentId"), id}},
                            errorMessage);
        const auto experiment = m_managers->experiments.constFind(id);
        if (id.isEmpty() || experiment == m_managers->experiments.constEnd())
        {
            if (errorMessage) *errorMessage = id.isEmpty()
                                                  ? QStringLiteral("Missing experimentId")
                                                  : QStringLiteral("Unknown experiment");
            return false;
        }
        if (m_managers->activeExperimentId != id
            || experiment->runState != ExperimentRunState::Running)
        {
            if (errorMessage) *errorMessage = QStringLiteral("Experiment is not running");
            return false;
        }
        m_managers->experimentCancelRequested = true;
        stopRecording();
        return action.done(true);
    }

    bool ScopeOneCore::pauseExperiment(const QString& experimentId, bool paused, QString* errorMessage)
    {
        const QString id = experimentId.trimmed();
        ActionRecord action(this, QStringLiteral("pause_experiment"),
                            {{QStringLiteral("experimentId"), id}, {QStringLiteral("paused"), paused}}, errorMessage);
        if (id.isEmpty() || m_managers->activeExperimentId != id)
        {
            if (errorMessage) *errorMessage = QStringLiteral("Experiment is not running");
            return false;
        }
        if (!experimentCanPause())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Only an experiment that takes its images event by event can pause");
            return false;
        }
        m_managers->recordingManager->setPaused(paused);
        emit experimentPausedChanged(paused);
        return action.done(true);
    }

    bool ScopeOneCore::experimentCanPause() const
    {
        return m_managers->recordingManager->runsSequence();
    }

    bool ScopeOneCore::experimentPaused() const
    {
        return m_managers->recordingManager->isPaused();
    }

    QString ScopeOneCore::activeExperimentId() const
    {
        return m_managers->activeExperimentId;
    }

    bool ScopeOneCore::experimentCancelRequested() const
    {
        return m_managers->experimentCancelRequested;
    }

    QStringList ScopeOneCore::experimentIds() const
    {
        return m_managers->experiments.keys();
    }

    bool ScopeOneCore::experimentDocument(const QString& experimentId,
                                          ExperimentDocument& document) const
    {
        const auto experiment = m_managers->experiments.constFind(experimentId.trimmed());
        if (experiment == m_managers->experiments.constEnd())
        {
            return false;
        }
        document = experiment.value();
        return true;
    }

    QStringList ScopeOneCore::recordingSessionIds() const
    {
        return m_managers->sessions.keys();
    }

    std::shared_ptr<ScopeOneCore::RecordingSessionData> ScopeOneCore::recordingSession(
        const QString& sessionId) const
    {
        return m_managers->sessions.value(sessionId.trimmed());
    }

    bool ScopeOneCore::closeRecordingSession(const QString& sessionId)
    {
        const QString id = sessionId.trimmed();
        ActionRecord action(this, QStringLiteral("session_close"), {{QStringLiteral("sessionId"), id}});
        const auto session = m_managers->sessions.value(id);
        if (!session)
        {
            return false;
        }
        m_managers->sessions.remove(id);
        // The experiment document stayed after its session was closed, so the event and frame
        // records of every closed recording were kept until ScopeOne exited
        if (id != m_managers->activeExperimentId)
        {
            m_managers->experiments.remove(id);
        }
        emit recordingSessionClosed(id);
        emit recordingSessionsChanged();
        return action.done(true);
    }

    void ScopeOneCore::registerRecordingSession(
        const std::shared_ptr<RecordingSessionData>& session)
    {
        const QString experimentId = session->capturePlan().experimentId.trimmed();
        m_managers->sessions.insert(experimentId, session);
        m_managers->experiments.insert(experimentId, session->experimentDocument());
        emit recordingSessionsChanged();
    }

    // Finalize the shared experiment state before notifying API and UI clients
    void ScopeOneCore::finalizeActiveExperiment(
        const std::shared_ptr<RecordingSessionData>& session)
    {
        const QString activeExperimentId = m_managers->activeExperimentId;
        if (activeExperimentId.isEmpty())
        {
            registerRecordingSession(session);
            return;
        }

        const ExperimentDocument currentPresentation = m_imageSceneModel->document();
        registerRecordingSession(session);
        const ExperimentDocument completedDocument = session->experimentDocument();

        if (currentPresentation.plan.experimentId == activeExperimentId)
        {
            if (session->isSaved())
            {
                m_imageSceneModel->applyValidatedDocument(completedDocument);
            }
            else
            {
                QString documentError;
                if (!m_imageSceneModel->setDocument(completedDocument, &documentError))
                {
                    qWarning().noquote()
                        << QStringLiteral("Failed to publish completed experiment: %1").arg(documentError);
                }
            }
        }

        {
            // The previews it stops belong to the experiment
            const ActionScope scope;
            for (const QString& cameraId : m_managers->experimentStartedPreviewCameraIds)
            {
                stopPreview(cameraId);
            }
        }
        m_managers->experimentStartedPreviewCameraIds.clear();
        m_managers->activeExperimentId.clear();
        m_managers->experimentCancelRequested = false;
        emit stagePositionChanged();
    }

    // Attaches the layer and markup state of the image scene to one session
    void ScopeOneCore::attachScenePresentation(const std::shared_ptr<RecordingSessionData>& session)
    {
        ExperimentDocument candidate = session->experimentDocument();
        filterRecordingPresentation(m_imageSceneModel->document(), candidate.layers, candidate.markups);
        QString errorMessage;
        if (!validateExperimentDocument(candidate, &errorMessage))
        {
            qWarning().noquote() << QStringLiteral("Failed to persist image presentation: %1").arg(errorMessage);
            return;
        }

        session->setPresentationState(candidate.layers, candidate.markups);
        registerRecordingSession(session);

        if (session->streamedToDisk())
        {
            const ExperimentPlan& plan = candidate.plan;
            QString metadataName = plan.metadataFileName.trimmed();
            if (metadataName.isEmpty())
            {
                metadataName = recordingMetadataFileName(plan.baseName);
            }
            else if (!metadataName.endsWith(QStringLiteral(".json"), Qt::CaseInsensitive))
            {
                metadataName += QStringLiteral(".json");
            }
            const QString outputDir = QDir(plan.saveDir).filePath(plan.baseName.trimmed());
            if (!saveExperimentDocument(QDir(outputDir).filePath(metadataName), candidate, &errorMessage))
            {
                qWarning().noquote() << QStringLiteral("Failed to persist image presentation: %1").arg(errorMessage);
            }
        }
    }

    // A snap copied the frame on screen, which was an old frame when the preview had stopped, or a
    // frame exposed before a stage move that had not reached the screen yet; a snap now takes only
    // frames exposed after it was asked for
    QString ScopeOneCore::snap(const QStringList& cameraIds, ExperimentPlan plan, QString* errorMessage)
    {
        ActionRecord action(this, QStringLiteral("snap"),
                            {{QStringLiteral("cameraIds"), QJsonArray::fromStringList(cameraIds)}}, errorMessage);
        for (const QString& cameraId : cameraIds)
        {
            // A camera that is not there never sent the frame, and the snap waited for its timeout
            if (!m_cameraIds.contains(cameraId))
            {
                if (errorMessage) *errorMessage = QStringLiteral("Camera is not available: %1").arg(cameraId);
                return {};
            }
        }
        if (cameraIds.isEmpty() || m_configurationOperationRunning)
        {
            if (errorMessage) *errorMessage = QStringLiteral("No camera is available");
            return {};
        }
        // The snap stopped the hardware sequence of the experiment or came out dark between its events
        if (m_managers->recordingManager->runsSequence())
        {
            if (errorMessage) *errorMessage = QStringLiteral("An experiment is taking the images of the cameras");
            return {};
        }
        const QStringList runningCameraIds = runningPreviewCameraIds();
        QStringList stoppedCameraIds;
        for (const QString& cameraId : cameraIds)
        {
            if (!runningCameraIds.contains(cameraId)) stoppedCameraIds.append(cameraId);
        }
        // A second snap waited for the first one and still exposed after its client had given up
        if (m_snapExposing && !stoppedCameraIds.isEmpty())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Another snap is being taken");
            return {};
        }
        const quint64 askedNs = timestampNs();
        PendingSnap pending;
        pending.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        plan.experimentId = pending.id;
        plan.cameraIds = cameraIds;
        // The gallery tells a snap from a recording by this suffix
        plan.baseName = (plan.baseName.isEmpty() ? QStringLiteral("snap") : plan.baseName) + QStringLiteral("_capture_")
            + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_hhmmss_zzz"));
        plan.streamToDisk = false;
        pending.plan = plan;
        for (const QString& cameraId : cameraIds)
        {
            if (stoppedCameraIds.contains(cameraId)) continue;
            // A driver stamps the start or the end of the exposure; a frame stamped one exposure
            // after the call was exposed after it either way
            double exposureMs = 0.0;
            m_managers->hardwareRuntime->getExposure(cameraId, exposureMs);
            pending.previewAfterNs.insert(cameraId, askedNs + static_cast<quint64>(exposureMs * 1e6));
        }
        m_pendingSnaps.append(pending);
        // The cameras that are not running take one frame together off the GUI thread, as an MDA event does
        if (!stoppedCameraIds.isEmpty())
        {
            m_snapExposing = true;
            m_snapThreadPool->start([this, snapId = pending.id, stoppedCameraIds,
                                     run = m_managers->hardwareRuntime->currentRun()]()
            {
                const HardwareRuntime::RunContext runContext(run);
                QMap<QString, ImageFrame> frames;
                QHash<QString, double> exposuresMs;
                QString error;
                const bool ok = m_managers->hardwareRuntime->snap(stoppedCameraIds, frames, exposuresMs, &error);
                QMetaObject::invokeMethod(this, [this, snapId, ok, frames, error, exposuresMs]()
                {
                    m_snapExposing = false;
                    // Handed over before they count, as a snap that used up the light budget was
                    // ended by its own halt and its frame lost
                    if (ok)
                    {
                        for (const ImageFrame& frame : frames)
                        {
                            addSnapFrame(snapId, frame);
                        }
                    }
                    else
                    {
                        failSnap(snapId, error.isEmpty() ? QStringLiteral("Failed to snap") : error);
                    }
                    // The frame of a camera that is not running comes past framesAcquired, and
                    // snaps lit the sample without counting against the light budget
                    for (auto it = frames.cbegin(); it != frames.cend(); ++it)
                    {
                        addLightExposure(it.key(), 1, exposuresMs.value(it.key()));
                    }
                }, Qt::QueuedConnection);
            });
        }
        action.done(true);
        return pending.id;
    }

    void ScopeOneCore::cancelSnap(const QString& snapId)
    {
        m_pendingSnaps.removeIf([&snapId](const PendingSnap& pending) { return pending.id == snapId; });
    }

    void ScopeOneCore::failSnap(const QString& snapId, const QString& errorMessage)
    {
        if (m_pendingSnaps.removeIf([&snapId](const PendingSnap& pending) { return pending.id == snapId; }) > 0)
        {
            emit snapFinished(snapId, nullptr, errorMessage);
        }
    }

    // A snap waited for the next frame of a preview that had stopped, until its timeout or until the
    // first frame of a later preview
    void ScopeOneCore::failSnapsWithoutPreview()
    {
        const QStringList running = runningPreviewCameraIds();
        for (const PendingSnap& pending : QList<PendingSnap>(m_pendingSnaps))
        {
            for (auto it = pending.previewAfterNs.cbegin(); it != pending.previewAfterNs.cend(); ++it)
            {
                if (!running.contains(it.key()) && !pending.frames.contains(it.key()))
                {
                    failSnap(pending.id, QStringLiteral("The preview of %1 stopped before the snap had its frame")
                                             .arg(it.key()));
                    break;
                }
            }
        }
    }

    // Collects the frames of one snap and hands on its session once every camera has one
    void ScopeOneCore::addSnapFrame(const QString& snapId, const ImageFrame& frame)
    {
        const auto it = std::find_if(m_pendingSnaps.begin(), m_pendingSnaps.end(),
                                     [&snapId](const PendingSnap& pending) { return pending.id == snapId; });
        if (it == m_pendingSnaps.end())
        {
            return;
        }
        it->frames.insert(frame.cameraId, frame);
        if (it->frames.size() < it->plan.cameraIds.size())
        {
            return;
        }
        const PendingSnap pending = *it;
        m_pendingSnaps.erase(it);
        QList<ImageFrame> frames;
        for (const QString& cameraId : pending.plan.cameraIds)
        {
            frames.append(pending.frames.value(cameraId));
        }
        const auto session = createFrameSession(frames, pending.plan);
        attachScenePresentation(session);
        emit snapFinished(snapId, session, {});
    }

    // Queue one session copy for background writing
    bool ScopeOneCore::queueRecordingSessionSave(
        const std::shared_ptr<RecordingSessionData>& sourceSession,
        const std::shared_ptr<RecordingSessionData>& saveSession,
        const QString& cameraId)
    {
        if (!sourceSession || !saveSession || m_sessionsSaving.contains(sourceSession.get()))
        {
            return false;
        }
        saveSession->m_frames.clear();
        saveSession->clearOutputFiles();
        saveSession->m_manifest.output.streamedToDisk = false;
        m_sessionsSaving.insert(sourceSession.get());
        auto* watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcher<QString>::finished,
                this, [this, watcher, sourceSession, saveSession, cameraId]()
                {
                    m_sessionsSaving.remove(sourceSession.get());
                    if (cameraId.isEmpty())
                    {
                        sourceSession->applySaveStateFrom(*saveSession);
                        registerRecordingSession(sourceSession);
                        emit recordingSessionSaveFinished(sourceSession);
                    }
                    else
                    {
                        emit recordingSessionCameraSaveFinished(
                            sourceSession,
                            cameraId,
                            saveSession->isSaved(),
                            saveSession->saveMessage());
                    }
                    watcher->deleteLater();
                });
        watcher->setFuture(QtConcurrent::run([saveSession, sourceSession]()
        {
            return RecordingManager::saveSessionToDisk(saveSession, sourceSession);
        }));
        return true;
    }

    // Save a completed session on a worker thread
    bool ScopeOneCore::saveRecordingSession(const std::shared_ptr<RecordingSessionData>& session)
    {
        ActionRecord action(this, QStringLiteral("session_save"),
                            {{QStringLiteral("sessionId"), session ? session->capturePlan().experimentId : QString()}});
        if (!session)
        {
            return false;
        }
        // Only the scene that shows this session describes its display; attaching any other
        // scene gave external frames and old recordings layers that are not theirs
        if (m_imageSceneModel->document().plan.experimentId == session->capturePlan().experimentId)
        {
            attachScenePresentation(session);
        }
        auto saveSession = session->cloneForSave();
        ExperimentPlan plan = saveSession->capturePlan();
        if (plan.metadataFileName.trimmed().isEmpty())
        {
            plan.metadataFileName = recordingMetadataFileName(plan.baseName);
            saveSession->setCapturePlan(plan);
        }
        return action.done(queueRecordingSessionSave(session, saveSession));
    }

    // Apply output options to a detached session copy before writing
    bool ScopeOneCore::saveRecordingSession(
        const std::shared_ptr<RecordingSessionData>& session,
        const RecordingSaveOptions& saveOptions)
    {
        // The fields of the session_save request
        const QString formatName = saveOptions.format == RecordingFormat::Tiff     ? QStringLiteral("tiff")
                                   : saveOptions.format == RecordingFormat::Binary  ? QStringLiteral("binary")
                                   : saveOptions.format == RecordingFormat::OmeZarr ? QStringLiteral("ome-zarr")
                                                                                     : QStringLiteral("ome-tiff");
        ActionRecord action(this, QStringLiteral("session_save"),
                            {{QStringLiteral("sessionId"), session ? session->capturePlan().experimentId : QString()},
                             {QStringLiteral("saveDir"), saveOptions.saveDir},
                             {QStringLiteral("baseName"), saveOptions.baseName},
                             {QStringLiteral("format"), formatName},
                             {QStringLiteral("compression"), saveOptions.enableCompression},
                             {QStringLiteral("compressionLevel"), saveOptions.compressionLevel}});
        if (!session)
        {
            return false;
        }
        // Only the scene that shows this session describes its display; attaching any other
        // scene gave external frames and old recordings layers that are not theirs
        if (m_imageSceneModel->document().plan.experimentId == session->capturePlan().experimentId)
        {
            attachScenePresentation(session);
        }
        auto saveSession = session->cloneForSave();
        ExperimentPlan plan = saveSession->capturePlan();
        applySaveOptions(saveOptions, plan);
        saveSession->setCapturePlan(plan);
        return action.done(queueRecordingSessionSave(session, saveSession));
    }

    // Save only the camera stack represented by one image document
    bool ScopeOneCore::saveRecordingSessionCamera(
        const std::shared_ptr<RecordingSessionData>& session,
        const QString& cameraId,
        const RecordingSaveOptions& saveOptions,
        const ExperimentDocument* presentation)
    {
        const QString sourceCameraId = cameraId.trimmed();
        const QString formatName = saveOptions.format == RecordingFormat::Tiff     ? QStringLiteral("tiff")
                                   : saveOptions.format == RecordingFormat::Binary  ? QStringLiteral("binary")
                                   : saveOptions.format == RecordingFormat::OmeZarr ? QStringLiteral("ome-zarr")
                                                                                     : QStringLiteral("ome-tiff");
        ActionRecord action(this, QStringLiteral("save_image_window"),
                            {{QStringLiteral("sessionId"), session ? session->capturePlan().experimentId : QString()},
                             {QStringLiteral("cameraId"), sourceCameraId},
                             {QStringLiteral("saveDir"), saveOptions.saveDir},
                             {QStringLiteral("baseName"), saveOptions.baseName},
                             {QStringLiteral("format"), formatName},
                             {QStringLiteral("compression"), saveOptions.enableCompression},
                             {QStringLiteral("compressionLevel"), saveOptions.compressionLevel}});
        if (!session || sourceCameraId.isEmpty()
            || session->recordedFrameCount(sourceCameraId) <= 0)
        {
            return false;
        }
        auto saveSession = session->cloneForSave();
        ExperimentPlan plan = saveSession->capturePlan();
        plan.cameraIds = {sourceCameraId};
        applySaveOptions(saveOptions, plan);
        saveSession->setCapturePlan(plan);
        QList<AcquisitionEventRecord> cameraEvents;
        for (const AcquisitionEventRecord& record : saveSession->m_manifest.events)
        {
            const auto frame = record.frames.constFind(sourceCameraId);
            if (frame == record.frames.constEnd())
            {
                continue;
            }
            AcquisitionEventRecord cameraRecord = record;
            cameraRecord.event.cameraIds = {sourceCameraId};
            cameraRecord.frames = {{sourceCameraId, frame.value()}};
            cameraEvents.append(std::move(cameraRecord));
        }
        saveSession->m_manifest.events = std::move(cameraEvents);
        if (presentation)
        {
            filterRecordingPresentation(
                *presentation, saveSession->m_manifest.layers, saveSession->m_manifest.markups);
        }
        else
        {
            saveSession->m_manifest.layers.clear();
            saveSession->m_manifest.markups.clear();
        }
        return action.done(queueRecordingSessionSave(session, saveSession, sourceCameraId));
    }

    // Reads one recording frame on the serialized session IO worker
    quint64 ScopeOneCore::requestRecordingSessionFrame(
        const std::shared_ptr<RecordingSessionData>& session,
        const QString& cameraId,
        int index)
    {
        const QString camera = cameraId.trimmed();
        if (!session || camera.isEmpty() || index < 0)
        {
            return 0;
        }

        const quint64 requestId = ++m_nextSessionFrameRequestId;
        auto* watcher = new QFutureWatcher<ImageFrame>(this);
        connect(watcher, &QFutureWatcher<ImageFrame>::finished,
                this, [this, watcher, requestId, session, camera, index]()
        {
            emit recordingSessionFrameReady(
                requestId, session, camera, index, watcher->result());
            watcher->deleteLater();
        });
        watcher->setFuture(QtConcurrent::run(
            m_sessionFrameThreadPool.get(),
            [session, camera, index]()
            {
                return session->imageFrameAt(camera, index);
            }));
        return requestId;
    }
} // namespace scopeone::core
