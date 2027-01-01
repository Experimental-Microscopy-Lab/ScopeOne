#include "internal/OperationManager.h"

#include "internal/FrameBufferUtils.h"
#include "internal/HardwareRuntime.h"
#include "scopeone/Clock.h"
#include "scopeone/Operations.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QMetaObject>
#include <QTextStream>
#include <QPointF>
#include <QSet>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <type_traits>

namespace scopeone::core::internal
{
    // Filled by direct connections on Core's thread and read by the operation thread. Core's calls
    // post their results here too, so one condition variable wakes every wait.
    struct OperationManager::Shared
    {
        std::mutex mutex;
        std::condition_variable wake;
        bool running{false};
        bool canceled{false};
        QString frameCameraId;
        int framesSeen{0};
        // The frames counted before one is kept: 2 drops the frame that may have been exposed
        // during a change
        int framesWanted{2};
        // The frames the operation has looked at, and those it will, 0 when they depend on what it sees
        int framesTaken{0};
        int framesTotal{0};
        // The reference frame of correct_drift per camera, kept between runs
        QHash<QString, cv::Mat> driftReferences;
        ImageFrame frame;
        QSet<quint64> finishedMoves;
        QHash<quint64, QString> failedMoves;
        // When each move finished, on the clock of the frames
        QHash<quint64, quint64> moveFinishedNs;
    };

    namespace
    {
        // Added to two exposures for the frame wait, measured after the settle time
        constexpr int kFrameMarginMs = 2000;

        // Thrown by the context to end an operation, which then returns its stages to where they were
        struct OperationStop
        {
            bool canceled{false};
            QString message;
        };

        // One run of an operation as it happened: every move the operation sent and when it finished, every
        // position it read and every frame it looked at, in steps.csv, each frame as a TIFF in
        // frames/, and the operation, its parameters and its outcome in episode.json. All times are
        // scopeone::core::timestampNs, the clock of the frames.
        class Episode
        {
        public:
            explicit Episode(QString folder)
                : m_folder(std::move(folder)),
                  m_steps(QDir(m_folder).filePath(QStringLiteral("steps.csv")))
            {
                QDir().mkpath(QDir(m_folder).filePath(QStringLiteral("frames")));
                m_steps.open(QIODevice::WriteOnly | QIODevice::Text);
                m_out.setDevice(&m_steps);
                m_out << "timestampNs,event,device,x,y,z,frameIndex,file\n";
            }

            QString folder() const { return m_folder; }

            // A move the operation sent, with the target, or the offset for move_relative
            void move(quint64 timeNs, const char* event, const QString& device,
                      std::optional<double> x, std::optional<double> y, std::optional<double> z)
            {
                row(timeNs, event, device, x, y, z, {}, {});
            }

            void moved(quint64 timeNs, const QString& device) { row(timeNs, "moved", device, {}, {}, {}, {}, {}); }

            void position(quint64 timeNs, const QString& device,
                          std::optional<double> x, std::optional<double> y, std::optional<double> z)
            {
                row(timeNs, "position", device, x, y, z, {}, {});
            }

            void frame(const ImageFrame& frame)
            {
                const QString file = QStringLiteral("frames/%1.tif").arg(++m_frames, 6, 10, QLatin1Char('0'));
                // Uncompressed, as OpenCV's default LZW needs an extra codec in tifffile and other readers
                cv::imwrite(QDir(m_folder).filePath(file).toStdString(), frameMatView(frame),
                            {cv::IMWRITE_TIFF_COMPRESSION, 1});
                row(frame.timestampNs, "frame", frame.cameraId, {}, {}, {}, frame.frameIndex, file);
            }

            void finish(const QJsonObject& description)
            {
                m_out.flush();
                m_steps.close();
                QFile file(QDir(m_folder).filePath(QStringLiteral("episode.json")));
                file.open(QIODevice::WriteOnly);
                file.write(QJsonDocument(description).toJson());
            }

        private:
            void row(quint64 timeNs, const char* event, const QString& device, std::optional<double> x,
                     std::optional<double> y, std::optional<double> z, std::optional<quint64> frameIndex,
                     const QString& file)
            {
                const auto number = [](std::optional<double> value)
                { return value ? QString::number(*value, 'g', 12) : QString(); };
                // Device ids may hold commas, which CSV quotes
                const QString quoted = device.contains(QLatin1Char(',')) || device.contains(QLatin1Char('"'))
                    ? QLatin1Char('"') + QString(device).replace(QLatin1Char('"'), QStringLiteral("\"\"")) + QLatin1Char('"')
                    : device;
                m_out << timeNs << ',' << event << ',' << quoted << ',' << number(x) << ',' << number(y) << ','
                      << number(z) << ',' << (frameIndex ? QString::number(*frameIndex) : QString()) << ','
                      << file << '\n';
            }

            QString m_folder;
            QFile m_steps;
            QTextStream m_out;
            int m_frames{0};
        };

        class Context
        {
        public:
            Context(ScopeOneCore* core, std::shared_ptr<OperationManager::Shared> shared, Episode* episode,
                    const HardwareRuntime::Run& operationRun)
                : m_core(core),
                  m_shared(std::move(shared)),
                  m_episode(episode),
                  m_run(operationRun)
            {
            }

            // A fixed frame timeout failed every operation on exposures of a second or more, so the
            // wait follows the exposure of the camera, read once here
            void useCamera(const QString& cameraId)
            {
                const double exposureMs = onCore([cameraId](ScopeOneCore* core)
                {
                    double value = 0.0;
                    return core->readExposure(cameraId, value) ? value : 0.0;
                });
                m_frameTimeoutMs = kFrameMarginMs + static_cast<int>(std::ceil(2.0 * exposureMs));
            }

            // Runs f on Core's thread and waits for its result. A blocking queued call could not
            // be woken by a cancel, so shutdown would wait on a Core that no longer runs events.
            template <typename F>
            std::invoke_result_t<F, ScopeOneCore*> onCore(F f)
            {
                using Result = std::invoke_result_t<F, ScopeOneCore*>;
                const auto result = std::make_shared<std::optional<Result>>();
                QMetaObject::invokeMethod(m_core, [core = m_core, shared = m_shared, result, f, run = m_run]()
                {
                    // The moves of an operation are logged by the device layer under the name of the operation
                    const HardwareRuntime::RunContext runContext(run);
                    Result value = f(core);
                    const std::lock_guard lock(shared->mutex);
                    *result = std::move(value);
                    shared->wake.notify_all();
                }, Qt::QueuedConnection);
                std::unique_lock lock(m_shared->mutex);
                waitUntil(lock, -1, [&result]() { return result->has_value(); });
                return std::move(**result);
            }

            // Waits settleMs, drops the first frame, which may have been exposed during the move,
            // and returns the next one
            ImageFrame frameAfterSettle(const QString& cameraId, int settleMs)
            {
                std::unique_lock lock(m_shared->mutex);
                waitUntil(lock, settleMs, []() { return false; });
                return waitFrame(lock, cameraId, 2);
            }

            // The next frame of the camera, for frames in a row at one setting
            ImageFrame nextFrame(const QString& cameraId)
            {
                std::unique_lock lock(m_shared->mutex);
                return waitFrame(lock, cameraId, 1);
            }

            void setExposure(const QString& cameraId, double exposureMs)
            {
                const QString error = onCore([cameraId, exposureMs](ScopeOneCore* core)
                {
                    const ScopeOneCore::ActionScope scope;
                    QString message;
                    return core->setExposure(cameraId, exposureMs, &message)
                        ? QString{} : (message.isEmpty() ? QStringLiteral("Failed to set the exposure") : message);
                });
                if (!error.isEmpty())
                {
                    throw OperationStop{false, error};
                }
                useCamera(cameraId);
            }

            std::shared_ptr<OperationManager::Shared> shared() const { return m_shared; }

            // Each move and read is stamped on Core's thread, where it is sent to the device
            void moveZTo(const QString& stage, double z)
            {
                const auto [timeNs, commandId] = onCore([stage, z](ScopeOneCore* core)
                {
                    // The moves belong to the operation, which is logged when it starts
                    const ScopeOneCore::ActionScope scope;
                    return std::pair{timestampNs(), core->moveZTo(stage, z)};
                });
                if (m_episode) m_episode->move(timeNs, "move", stage, {}, {}, z);
                waitForMove(commandId, stage);
            }

            void moveXYTo(const QString& stage, double x, double y)
            {
                const auto [timeNs, commandId] = onCore([stage, x, y](ScopeOneCore* core)
                {
                    const ScopeOneCore::ActionScope scope;
                    return std::pair{timestampNs(), core->moveXYTo(stage, x, y)};
                });
                if (m_episode) m_episode->move(timeNs, "move", stage, x, y, {});
                waitForMove(commandId, stage);
            }

            void moveXYRelative(const QString& stage, double dx, double dy)
            {
                const auto [timeNs, commandId] = onCore([stage, dx, dy](ScopeOneCore* core)
                {
                    const ScopeOneCore::ActionScope scope;
                    return std::pair{timestampNs(), core->moveXYRelative(stage, dx, dy)};
                });
                if (m_episode) m_episode->move(timeNs, "move_relative", stage, dx, dy, {});
                waitForMove(commandId, stage);
            }

            double readZ(const QString& stage)
            {
                const auto [timeNs, z] = onCore([stage](ScopeOneCore* core)
                {
                    double value = 0.0;
                    const quint64 time = timestampNs();
                    return std::pair{time, core->readZPosition(stage, value) ? std::optional<double>(value)
                                                                             : std::nullopt};
                });
                if (!z)
                {
                    throw OperationStop{false, QStringLiteral("Failed to read the focus position")};
                }
                if (m_episode) m_episode->position(timeNs, stage, {}, {}, *z);
                return *z;
            }

            QPointF readXY(const QString& stage)
            {
                const auto [timeNs, position] = onCore([stage](ScopeOneCore* core)
                {
                    double x = 0.0;
                    double y = 0.0;
                    const quint64 time = timestampNs();
                    return std::pair{time, core->readXYPosition(stage, x, y) ? std::optional<QPointF>(QPointF(x, y))
                                                                             : std::nullopt};
                });
                if (!position)
                {
                    throw OperationStop{false, QStringLiteral("Failed to read the stage position")};
                }
                if (m_episode) m_episode->position(timeNs, stage, position->x(), position->y(), {});
                return *position;
            }

            void expectFrames(int count)
            {
                const std::lock_guard lock(m_shared->mutex);
                m_shared->framesTotal = count;
            }

            // Runs on Core's thread when the operation fails or is canceled
            void onAbort(std::function<void(ScopeOneCore*)> action) { m_abortActions.append(std::move(action)); }
            QList<std::function<void(ScopeOneCore*)>> abortActions() const { return m_abortActions; }
            // Runs on Core's thread when the operation completes
            void onFinish(std::function<void(ScopeOneCore*)> action) { m_finishActions.append(std::move(action)); }
            QList<std::function<void(ScopeOneCore*)>> finishActions() const { return m_finishActions; }

        private:
            ImageFrame waitFrame(std::unique_lock<std::mutex>& lock, const QString& cameraId, int wanted)
            {
                m_shared->frameCameraId = cameraId;
                m_shared->framesSeen = 0;
                m_shared->framesWanted = wanted;
                if (!waitUntil(lock, m_frameTimeoutMs, [this, wanted]() { return m_shared->framesSeen >= wanted; }))
                {
                    throw OperationStop{false, QStringLiteral("Timed out waiting for camera frame")};
                }
                ImageFrame frame = std::exchange(m_shared->frame, ImageFrame{});
                ++m_shared->framesTaken;
                lock.unlock();
                if (m_episode) m_episode->frame(frame);
                return frame;
            }

            // A cancel wakes every wait and ends the operation. A negative timeout waits until done.
            template <typename Predicate>
            bool waitUntil(std::unique_lock<std::mutex>& lock, int timeoutMs, Predicate done)
            {
                const auto stop = [this, &done]() { return m_shared->canceled || done(); };
                bool finished = true;
                if (timeoutMs < 0)
                {
                    m_shared->wake.wait(lock, stop);
                }
                else
                {
                    finished = m_shared->wake.wait_for(lock, std::chrono::milliseconds(timeoutMs), stop);
                }
                if (m_shared->canceled)
                {
                    throw OperationStop{true, QStringLiteral("Canceled")};
                }
                return finished;
            }

            void waitForMove(quint64 commandId, const QString& stage)
            {
                if (commandId == 0)
                {
                    throw OperationStop{false, QStringLiteral("Stage move failed")};
                }
                std::unique_lock lock(m_shared->mutex);
                waitUntil(lock, -1, [this, commandId]() { return m_shared->finishedMoves.contains(commandId); });
                m_shared->finishedMoves.remove(commandId);
                const quint64 finishedNs = m_shared->moveFinishedNs.take(commandId);
                if (m_episode) m_episode->moved(finishedNs, stage);
                if (m_shared->failedMoves.contains(commandId))
                {
                    const QString error = m_shared->failedMoves.take(commandId);
                    throw OperationStop{false, error.isEmpty() ? QStringLiteral("Stage move failed") : error};
                }
            }

            ScopeOneCore* m_core;
            std::shared_ptr<OperationManager::Shared> m_shared;
            Episode* m_episode;
            HardwareRuntime::Run m_run;
            QList<std::function<void(ScopeOneCore*)>> m_abortActions;
            QList<std::function<void(ScopeOneCore*)>> m_finishActions;
            int m_frameTimeoutMs{kFrameMarginMs};
        };

        cv::Mat pixels(const ImageFrame& frame)
        {
            const cv::Mat view = frameMatView(frame);
            if (view.empty())
            {
                throw OperationStop{false, QStringLiteral("Unsupported frame format")};
            }
            return view;
        }

        // Normalized variance, sum((I-mean)^2)/(N*mean), as Micro-Manager's OughtaFocus offers it, of the
        // whole frame or of a square of regionPx at its centre
        double normalizedVariance(const ImageFrame& frame, int regionPx)
        {
            cv::Mat image = pixels(frame);
            if (regionPx > 0)
            {
                const int width = std::min(regionPx, image.cols);
                const int height = std::min(regionPx, image.rows);
                image = image(cv::Rect((image.cols - width) / 2, (image.rows - height) / 2, width, height));
            }
            cv::Scalar mean;
            cv::Scalar stdDev;
            cv::meanStdDev(image, mean, stdDev);
            return stdDev[0] * stdDev[0] / mean[0];
        }

        // Sweeps start z +- rangeUm/2 in stepUm steps, then the best z +- stepUm in stepUm/5 steps,
        // and ends at the z of the highest metric. No z leaves the requested range, as the objective
        // could hit the sample.
        QJsonObject autofocus(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const QString stage = parameters.value(QStringLiteral("zStageId")).toString();
            // The defaults of Micro-Manager's OughtaFocus, search range 10 um and z step 1 um
            const double rangeUm = parameters.value(QStringLiteral("rangeUm")).toDouble();
            const double stepUm = parameters.value(QStringLiteral("stepUm")).toDouble();
            const int settleMs = parameters.value(QStringLiteral("settleMs")).toInt();
            const int regionPx = parameters.value(QStringLiteral("regionPx")).toInt();

            context.useCamera(camera);
            const double startZ = context.readZ(stage);
            const double lowZ = startZ - rangeUm / 2.0;
            const double highZ = startZ + rangeUm / 2.0;
            context.onAbort([stage, startZ](ScopeOneCore* core) { core->moveZTo(stage, startZ); });
            double bestZ = startZ;
            double bestMetric = -1.0;
            double minZ = startZ;
            double maxZ = startZ;
            QJsonArray samples;
            const auto sweep = [&](double fromZ, double toZ, double step, int framesAfter)
            {
                // Centred on the middle of the span, so a step wider than the span samples the middle
                // The tolerance keeps a span of whole steps from losing its last sample to rounding
                const int count = static_cast<int>(std::floor((toZ - fromZ) / step + 1e-9));
                context.expectFrames(static_cast<int>(samples.size()) + count + 1 + framesAfter);
                const double firstZ = (fromZ + toZ - count * step) / 2.0;
                for (int i = 0; i <= count; ++i)
                {
                    const double z = firstZ + i * step;
                    context.moveZTo(stage, z);
                    const double metric = normalizedVariance(context.frameAfterSettle(camera, settleMs), regionPx);
                    samples.append(QJsonObject{{QStringLiteral("z"), z}, {QStringLiteral("metric"), metric}});
                    minZ = samples.size() == 1 ? z : std::min(minZ, z);
                    maxZ = samples.size() == 1 ? z : std::max(maxZ, z);
                    if (metric > bestMetric)
                    {
                        bestMetric = metric;
                        bestZ = z;
                    }
                }
            };
            // The fine sweep takes 11 frames, and fewer at an end of the range
            sweep(lowZ, highZ, stepUm, 11);
            sweep(std::max(lowZ, bestZ - stepUm), std::min(highZ, bestZ + stepUm), stepUm / 5.0, 0);
            context.moveZTo(stage, bestZ);
            // A best z at the lowest or highest z sampled may not be the peak, which can lie outside the range
            const bool atEdge = bestZ == minZ || bestZ == maxZ;
            return {{QStringLiteral("z"), bestZ},
                    {QStringLiteral("metric"), bestMetric},
                    {QStringLiteral("atEdge"), atEdge},
                    {QStringLiteral("samples"), samples}};
        }

        // Moves the stage by one step in x and in y and measures how far the image shifts. Phase
        // correlation wraps at half the frame, and a step given by the caller came out too large
        // without any sign, so as Micro-Manager's pixel calibrator does the step starts at 1 um, grows
        // until the image moves a few pixels, and the last step moves it a quarter of the frame.
        QJsonObject calibrateStage(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const QString stage = parameters.value(QStringLiteral("xyStageId")).toString();
            const int settleMs = parameters.value(QStringLiteral("settleMs")).toInt();

            context.useCamera(camera);
            const QPointF start = context.readXY(stage);
            context.onAbort([stage, start](ScopeOneCore* core) { core->moveXYTo(stage, start.x(), start.y()); });
            const auto frame = [&context, &camera, settleMs]()
            {
                cv::Mat f;
                pixels(context.frameAfterSettle(camera, settleMs)).convertTo(f, CV_32F);
                return f;
            };
            cv::Mat window;
            cv::Point2d shiftX;
            cv::Point2d shiftY;
            double returnErrorPx = 0.0;
            const auto measure = [&](double stepUm)
            {
                const cv::Mat f0 = frame();
                context.moveXYTo(stage, start.x() + stepUm, start.y());
                const cv::Mat f1 = frame();
                context.moveXYTo(stage, start.x(), start.y() + stepUm);
                const cv::Mat f2 = frame();
                context.moveXYTo(stage, start.x(), start.y());
                const cv::Mat f3 = frame();
                if (window.empty())
                {
                    cv::createHanningWindow(window, f0.size(), CV_32F);
                }
                shiftX = cv::phaseCorrelate(f0, f1, window);
                shiftY = cv::phaseCorrelate(f0, f2, window);
                // Back at the start the image must come back too. A camera whose image does not follow
                // the stage still gave shifts, and a transform made of them was stored as if measured.
                const cv::Point2d returnShift = cv::phaseCorrelate(f0, f3, window);
                returnErrorPx = std::hypot(returnShift.x, returnShift.y);
                return std::min(std::hypot(shiftX.x, shiftX.y), std::hypot(shiftY.x, shiftY.y));
            };
            double stepUm = 1.0;
            double smallerShiftPx = measure(stepUm);
            // A step four times larger moves the image less than 8 px, far from the wrap
            while (smallerShiftPx < 2.0 && stepUm < 1000.0)
            {
                stepUm *= 4.0;
                smallerShiftPx = measure(stepUm);
            }
            // On a still image all three shifts are noise below a pixel, and the return check alone
            // passed whenever the return noise came out smallest
            if (smallerShiftPx < 1.0)
            {
                throw OperationStop{false, QStringLiteral("The image did not move with the stage")};
            }
            const double largerShiftPx = std::max(std::hypot(shiftX.x, shiftX.y), std::hypot(shiftY.x, shiftY.y));
            stepUm *= std::min(window.cols, window.rows) / 4.0 / largerShiftPx;
            smallerShiftPx = measure(stepUm);
            if (returnErrorPx >= smallerShiftPx)
            {
                throw OperationStop{false, QStringLiteral("The image did not follow the stage: it moved %1 px "
                                                          "between two frames at the start position")
                                               .arg(returnErrorPx, 0, 'f', 1)};
            }
            // Pixels the image moves per micrometre of stage move, one column per stage axis
            const cv::Matx22d pixelsPerUm(shiftX.x / stepUm, shiftY.x / stepUm,
                                          shiftX.y / stepUm, shiftY.y / stepUm);
            const cv::Matx22d affine = pixelsPerUm.inv() * -1.0;
            const std::array<double, 4> values{affine(0, 0), affine(0, 1), affine(1, 0), affine(1, 1)};
            const double pixelSizeUm = std::sqrt(std::abs(cv::determinant(affine)));
            const QString group = parameters.value(QStringLiteral("group")).toString();
            const QString preset = parameters.value(QStringLiteral("preset")).toString();
            const QString error = context.onCore([camera, values, pixelSizeUm, group, preset](ScopeOneCore* core)
            {
                const ScopeOneCore::ActionScope scope;
                QString message;
                core->setCameraPixelSize(camera, pixelSizeUm, values, group, preset, &message);
                return message;
            });
            if (!error.isEmpty())
            {
                throw OperationStop{false, QStringLiteral("The measured transform could not be stored: %1").arg(error)};
            }
            return {{QStringLiteral("affine"), QJsonArray{values[0], values[1], values[2], values[3]}},
                    {QStringLiteral("pixelSizeUm"), pixelSizeUm},
                    {QStringLiteral("shiftXPx"), QJsonArray{shiftX.x, shiftX.y}},
                    {QStringLiteral("shiftYPx"), QJsonArray{shiftY.x, shiftY.y}},
                    {QStringLiteral("stepUm"), stepUm},
                    {QStringLiteral("returnErrorPx"), returnErrorPx}};
        }

        // Moves the stage so that pixel (x, y) of the camera frame comes to the centre
        QJsonObject center(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const QString stage = parameters.value(QStringLiteral("xyStageId")).toString();
            const std::optional<std::array<double, 4>> affine = context.onCore([camera](ScopeOneCore* core)
            {
                return core->cameraStageAffine(camera);
            });
            if (!affine)
            {
                throw OperationStop{false, QStringLiteral("Calibrate the stage first")};
            }
            context.useCamera(camera);
            const ImageFrame frame = context.frameAfterSettle(camera, 0);
            const double px = parameters.value(QStringLiteral("x")).toDouble() - (frame.width - 1) / 2.0;
            const double py = parameters.value(QStringLiteral("y")).toDouble() - (frame.height - 1) / 2.0;
            const double dxUm = (*affine)[0] * px + (*affine)[1] * py;
            const double dyUm = (*affine)[2] * px + (*affine)[3] * py;
            context.moveXYRelative(stage, dxUm, dyUm);
            return {{QStringLiteral("dxUm"), dxUm}, {QStringLiteral("dyUm"), dyUm}};
        }

        // The value below which the given fraction of the pixels lies
        double quantile(const ImageFrame& frame, double fraction)
        {
            cv::Mat values;
            pixels(frame).reshape(1, 1).convertTo(values, CV_32F);
            float* const begin = values.ptr<float>();
            float* const end = begin + values.total();
            float* const nth = begin + static_cast<qsizetype>(fraction * (values.total() - 1));
            std::nth_element(begin, nth, end);
            return *nth;
        }

        // Sets the exposure so that the 99.9th percentile of the frame, the brightest structure
        // without a few hot pixels, comes to a fraction of the full scale of the camera. The signal
        // is taken as linear in the exposure with an offset, so after the first step each step is
        // a secant through the last two frames, and a saturated frame quarters the exposure.
        QJsonObject autoExposure(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const double target = parameters.value(QStringLiteral("target")).toDouble();
            const double maxExposureMs = parameters.value(QStringLiteral("maxExposureMs")).toDouble();
            if (target >= 1.0)
            {
                throw OperationStop{false, QStringLiteral("target is a fraction of the full scale, below 1")};
            }
            context.useCamera(camera);
            const double startMs = context.onCore([camera](ScopeOneCore* core)
            {
                double value = 0.0;
                return core->readExposure(camera, value) ? value : 0.0;
            });
            if (startMs <= 0.0)
            {
                throw OperationStop{false, QStringLiteral("Failed to read the exposure")};
            }
            context.onAbort([camera, startMs](ScopeOneCore* core) { core->setExposure(camera, startMs); });
            double exposureMs = startMs;
            std::optional<std::pair<double, double>> previous;
            double fullScale = 0.0;
            double value = 0.0;
            bool saturated = false;
            for (int step = 0; step < 12; ++step)
            {
                const ImageFrame frame = context.frameAfterSettle(camera, 0);
                fullScale = std::ldexp(1.0, frame.bitsPerSample) - 1.0;
                value = quantile(frame, 0.999);
                const double goal = target * fullScale;
                saturated = value >= fullScale;
                // Within 5 % of the goal, the spread of the percentile between two frames of a bright sample
                if (!saturated && std::abs(value - goal) <= 0.05 * goal)
                {
                    break;
                }
                double nextMs = exposureMs / 4.0;
                if (!saturated)
                {
                    const bool secant = previous && previous->first != exposureMs && value > previous->second;
                    nextMs = secant
                        ? exposureMs + (goal - value) * (exposureMs - previous->first) / (value - previous->second)
                        : exposureMs * goal / std::max(value, 1.0);
                    previous = std::pair{exposureMs, value};
                }
                nextMs = std::clamp(nextMs, 0.01, maxExposureMs);
                if (nextMs == exposureMs)
                {
                    break;
                }
                exposureMs = nextMs;
                context.setExposure(camera, exposureMs);
            }
            return {{QStringLiteral("exposureMs"), exposureMs},
                    {QStringLiteral("percentile999"), value},
                    {QStringLiteral("fractionOfFullScale"), value / fullScale},
                    {QStringLiteral("saturated"), saturated},
                    {QStringLiteral("atMaxExposure"), exposureMs == maxExposureMs}};
        }

        // Measures how far the image moved from the reference frame of the camera by phase
        // correlation and moves the stage back with the transform of calibrate_stage. The first run
        // on a camera, or one asked for a new reference, keeps the frame as the reference.
        QJsonObject correctDrift(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const QString stage = parameters.value(QStringLiteral("xyStageId")).toString();
            const int settleMs = parameters.value(QStringLiteral("settleMs")).toInt();
            const std::optional<std::array<double, 4>> affine = context.onCore([camera](ScopeOneCore* core)
            {
                return core->cameraStageAffine(camera);
            });
            if (!affine)
            {
                throw OperationStop{false, QStringLiteral("Calibrate the stage first")};
            }
            context.useCamera(camera);
            const auto frame = [&]()
            {
                cv::Mat f;
                pixels(context.frameAfterSettle(camera, settleMs)).convertTo(f, CV_32F);
                return f;
            };
            const auto shared = context.shared();
            const cv::Mat current = frame();
            cv::Mat reference;
            {
                const std::lock_guard lock(shared->mutex);
                reference = shared->driftReferences.value(camera);
                if (reference.empty() || parameters.value(QStringLiteral("newReference")).toBool()
                    || reference.size() != current.size())
                {
                    shared->driftReferences.insert(camera, current);
                    reference = cv::Mat();
                }
            }
            if (reference.empty())
            {
                return {{QStringLiteral("reference"), true}};
            }
            cv::Mat window;
            cv::createHanningWindow(window, current.size(), CV_32F);
            double response = 0.0;
            const cv::Point2d shift = cv::phaseCorrelate(reference, current, window, &response);
            const double dxUm = (*affine)[0] * shift.x + (*affine)[1] * shift.y;
            const double dyUm = (*affine)[2] * shift.x + (*affine)[3] * shift.y;
            const QPointF start = context.readXY(stage);
            context.onAbort([stage, start](ScopeOneCore* core) { core->moveXYTo(stage, start.x(), start.y()); });
            context.moveXYRelative(stage, dxUm, dyUm);
            const cv::Point2d residual = cv::phaseCorrelate(reference, frame(), window);
            return {{QStringLiteral("reference"), false},
                    {QStringLiteral("shiftPx"), QJsonArray{shift.x, shift.y}},
                    {QStringLiteral("response"), response},
                    {QStringLiteral("dxUm"), dxUm},
                    {QStringLiteral("dyUm"), dyUm},
                    {QStringLiteral("residualPx"), QJsonArray{residual.x, residual.y}}};
        }

        // Averages frames of the camera into a 32 bit float TIFF, a dark frame with every light
        // source off, which are switched back on after, or a flat field with the light as it is
        QJsonObject acquireBackground(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const QString file = parameters.value(QStringLiteral("file")).toString();
            const int frames = parameters.value(QStringLiteral("frames")).toInt();
            const bool dark = parameters.value(QStringLiteral("dark")).toBool();
            context.useCamera(camera);
            if (dark)
            {
                // The hardware thread answers the light sources, so the operation thread waits for it,
                // not Core's thread
                const QList<ScopeOneCore::LightSource> sources = context.onCore([](ScopeOneCore* core)
                {
                    return core->lightSources();
                });
                const QList<ScopeOneCore::LightSourceState> states = context.onCore([sources](ScopeOneCore* core)
                {
                    return core->readLightSources(sources, true);
                }).result();
                // Filled as the lights go off, so a failure halfway switches back the ones already off
                const auto switchedOff = std::make_shared<QStringList>();
                const auto restore = [switchedOff](ScopeOneCore* core)
                {
                    for (const QString& name : *switchedOff)
                    {
                        core->setLightSourceEnabled(name, true);
                    }
                };
                context.onAbort(restore);
                context.onFinish(restore);
                for (qsizetype i = 0; i < sources.size() && i < states.size(); ++i)
                {
                    if (sources[i].enableProperty.isEmpty() || states[i].enable == sources[i].offValue)
                    {
                        continue;
                    }
                    const QString name = sources[i].name;
                    const QString error = context.onCore([name](ScopeOneCore* core)
                    {
                        const ScopeOneCore::ActionScope scope;
                        return core->setLightSourceEnabled(name, false);
                    }).result();
                    if (!error.isNull())
                    {
                        throw OperationStop{false, error};
                    }
                    switchedOff->append(name);
                }
            }
            cv::Mat sum;
            context.expectFrames(frames + 1);
            context.frameAfterSettle(camera, 0);
            for (int i = 0; i < frames; ++i)
            {
                cv::Mat f;
                pixels(context.nextFrame(camera)).convertTo(f, CV_64F);
                if (sum.empty())
                {
                    sum = f;
                }
                else if (f.size() != sum.size())
                {
                    throw OperationStop{false, QStringLiteral("The frame size changed")};
                }
                else
                {
                    sum += f;
                }
            }
            cv::Mat mean;
            sum.convertTo(mean, CV_32F, 1.0 / frames);
            QDir().mkpath(QFileInfo(file).absolutePath());
            if (!cv::imwrite(file.toStdString(), mean, {cv::IMWRITE_TIFF_COMPRESSION, 1}))
            {
                throw OperationStop{false, QStringLiteral("Failed to write %1").arg(file)};
            }
            cv::Scalar average;
            cv::Scalar spread;
            cv::meanStdDev(mean, average, spread);
            return {{QStringLiteral("file"), QFileInfo(file).absoluteFilePath()},
                    {QStringLiteral("frames"), frames},
                    {QStringLiteral("dark"), dark},
                    {QStringLiteral("mean"), average[0]},
                    {QStringLiteral("std"), spread[0]}};
        }

        // What runs each operation of operationDefinitions
        const QHash<QString, QJsonObject (*)(Context&, const QJsonObject&)> kFunctions{
            {QStringLiteral("autofocus"), autofocus},
            {QStringLiteral("auto_exposure"), autoExposure},
            {QStringLiteral("calibrate_stage"), calibrateStage},
            {QStringLiteral("center"), center},
            {QStringLiteral("correct_drift"), correctDrift},
            {QStringLiteral("acquire_background"), acquireBackground}
        };

        QString checkParameters(const OperationDefinition& operation, const QJsonObject& parameters)
        {
            for (const OperationParameter& parameter : operation.parameters)
            {
                const QJsonValue value = parameters.value(parameter.name);
                if (value.isUndefined())
                {
                    if (parameter.required)
                    {
                        return QStringLiteral("Missing parameter %1").arg(parameter.name);
                    }
                    continue;
                }
                const double number = value.toDouble();
                const bool valid = parameter.type == QStringLiteral("boolean") ? value.isBool()
                    : parameter.type == QStringLiteral("string")
                    ? !value.toString().trimmed().isEmpty()
                    : value.isDouble() && std::isfinite(number)
                        // The integers are waits, and a negative wait would never end
                        && (parameter.type != QStringLiteral("integer") || (number == std::floor(number) && number >= 0.0))
                        && (!parameter.positive || number > 0.0);
                if (!valid)
                {
                    return QStringLiteral("Invalid parameter %1").arg(parameter.name);
                }
            }
            return {};
        }
    }

    OperationManager::OperationManager(ScopeOneCore* core, HardwareRuntime* hardwareRuntime, QObject* parent)
        : QObject(parent),
          m_core(core),
          m_hardwareRuntime(hardwareRuntime),
          m_shared(std::make_shared<Shared>())
    {
        const std::shared_ptr<Shared> shared = m_shared;
        connect(core, &ScopeOneCore::newRawFrameReady, this, [shared](const ImageFrame& frame)
        {
            const std::lock_guard lock(shared->mutex);
            if (frame.cameraId != shared->frameCameraId)
            {
                return;
            }
            if (++shared->framesSeen >= shared->framesWanted)
            {
                shared->frame = frame;
                shared->frameCameraId.clear();
                shared->wake.notify_all();
            }
        }, Qt::DirectConnection);
        // A move can finish before the operation thread knows its id, so every finished id is kept
        connect(core, &ScopeOneCore::stageMoveFinished, this,
                [shared](quint64 commandId, const QString&, bool success, const QString& errorMessage)
        {
            const std::lock_guard lock(shared->mutex);
            if (!shared->running)
            {
                return;
            }
            shared->finishedMoves.insert(commandId);
            shared->moveFinishedNs.insert(commandId, timestampNs());
            if (!success)
            {
                shared->failedMoves.insert(commandId, errorMessage);
            }
            shared->wake.notify_all();
        }, Qt::DirectConnection);
    }

    bool OperationManager::start(const QString& name, const QJsonObject& requestParameters, QString* errorMessage)
    {
        const OperationDefinition* const operation = findOperation(name);
        if (!operation)
        {
            if (errorMessage) *errorMessage = QStringLiteral("Unknown operation %1").arg(name);
            return false;
        }
        // Core trims camera and device ids, so an untrimmed id would never match a frame
        QJsonObject parameters = requestParameters;
        for (const OperationParameter& parameter : operation->parameters)
        {
            if (!parameter.defaultValue.isNull() && !parameters.contains(parameter.name))
            {
                parameters.insert(parameter.name, parameter.defaultValue);
            }
            if (parameter.type == QStringLiteral("string") && parameters.contains(parameter.name))
            {
                parameters.insert(parameter.name, parameters.value(parameter.name).toString().trimmed());
            }
        }
        // A device left out is the one of its role, as Micro-Manager uses the core's default camera and stages
        const QHash<QString, QString> defaults{{QStringLiteral("cameraId"), m_core->cameraIds().value(0)},
                                               {QStringLiteral("xyStageId"), m_core->currentXYStageDevice()},
                                               {QStringLiteral("zStageId"), m_core->currentFocusDevice()}};
        for (const OperationParameter& parameter : operation->parameters)
        {
            if (defaults.contains(parameter.name) && parameters.value(parameter.name).toString().isEmpty())
            {
                parameters.insert(parameter.name, defaults.value(parameter.name));
            }
        }
        const QString error = checkParameters(*operation, parameters);
        if (!error.isEmpty())
        {
            if (errorMessage) *errorMessage = error;
            return false;
        }

        m_cameraId = parameters.value(QStringLiteral("cameraId")).toString();
        m_startedPreview = !m_core->runningPreviewCameraIds().contains(m_cameraId);
        if (m_startedPreview && !m_core->startPreview(m_cameraId))
        {
            m_startedPreview = false;
            if (errorMessage) *errorMessage = QStringLiteral("Failed to start camera preview");
            return false;
        }

        {
            const std::lock_guard lock(m_shared->mutex);
            m_shared->running = true;
            m_shared->canceled = false;
            m_shared->framesTaken = 0;
            m_shared->framesTotal = 0;
            m_shared->frameCameraId.clear();
            m_shared->finishedMoves.clear();
            m_shared->failedMoves.clear();
            m_shared->moveFinishedNs.clear();
        }
        // An episode folder is named by the local time the operation starts and the operation
        std::shared_ptr<Episode> episode;
        const QString episodeDirectory = m_core->episodeDirectory();
        if (!episodeDirectory.isEmpty())
        {
            episode = std::make_shared<Episode>(QDir(episodeDirectory).filePath(
                QStringLiteral("%1_%2").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz")), name)));
        }
        m_status = ScopeOneCore::OperationStatus{};
        m_status.state = ScopeOneCore::OperationState::Running;
        m_status.name = name;
        m_status.message = QStringLiteral("Running %1").arg(name);
        m_status.episode = episode ? episode->folder() : QString();
        m_thread = std::thread([this, shared = m_shared, run = kFunctions.value(name), name, parameters, episode,
                                operationRun = m_hardwareRuntime->newRun(name)]()
        {
            const quint64 startNs = timestampNs();
            Context context(m_core, shared, episode.get(), operationRun);
            ScopeOneCore::OperationStatus status;
            status.name = name;
            status.episode = episode ? episode->folder() : QString();
            try
            {
                status.result = run(context, parameters);
                status.state = ScopeOneCore::OperationState::Completed;
                status.message = QStringLiteral("%1 complete").arg(name);
            }
            catch (const OperationStop& stop)
            {
                status.state = stop.canceled ? ScopeOneCore::OperationState::Canceled
                                             : ScopeOneCore::OperationState::Failed;
                status.message = stop.message;
            }
            // An OpenCV error leaving the thread would end the process, for example frames that changed
            // size between two steps
            catch (const std::exception& error)
            {
                status.state = ScopeOneCore::OperationState::Failed;
                status.message = QString::fromStdString(error.what());
            }
            {
                const std::lock_guard lock(shared->mutex);
                shared->running = false;
                shared->frameCameraId.clear();
            }
            if (episode)
            {
                episode->finish({{QStringLiteral("operation"), name},
                                 {QStringLiteral("parameters"), parameters},
                                 {QStringLiteral("state"), ScopeOneCore::operationStateName(status.state)},
                                 {QStringLiteral("message"), status.message},
                                 {QStringLiteral("result"), status.result},
                                 {QStringLiteral("startNs"), QString::number(startNs)},
                                 {QStringLiteral("endNs"), QString::number(timestampNs())},
                                 {QStringLiteral("clock"), QStringLiteral("nanoseconds since the Unix epoch, system clock")}});
            }
            QMetaObject::invokeMethod(this, [this, status, abortActions = context.abortActions(),
                                             finishActions = context.finishActions(), operationRun]()
            {
                m_thread.join();
                {
                    // What an operation puts back is logged under its run, as its own moves are, and a halt
                    // refuses it as well
                    const HardwareRuntime::RunContext runContext(operationRun);
                    const ScopeOneCore::ActionScope scope;
                    for (const auto& action : status.state == ScopeOneCore::OperationState::Completed
                                                  ? finishActions : abortActions)
                    {
                        action(m_core);
                    }
                    if (m_startedPreview)
                    {
                        m_core->stopPreview(m_cameraId);
                    }
                }
                m_startedPreview = false;
                m_status = status;
                emit finished(this->status());
            }, Qt::QueuedConnection);
        });
        return true;
    }

    ScopeOneCore::OperationStatus OperationManager::status() const
    {
        ScopeOneCore::OperationStatus status = m_status;
        const std::lock_guard lock(m_shared->mutex);
        status.frames = m_shared->framesTaken;
        status.totalFrames = m_shared->framesTotal;
        return status;
    }

    void OperationManager::cancel()
    {
        const std::lock_guard lock(m_shared->mutex);
        m_shared->canceled = true;
        m_shared->wake.notify_all();
    }

    void OperationManager::shutdown()
    {
        cancel();
        if (m_thread.joinable())
        {
            m_thread.join();
        }
    }
}
