#include "internal/SkillManager.h"

#include "internal/DefocusModel.h"
#include "internal/FrameBufferUtils.h"
#include "scopeone/Clock.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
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
    DefocusModelLoader& defocusModelLoader()
    {
        static DefocusModelLoader loader;
        return loader;
    }

    // Filled by direct connections on Core's thread and read by the skill thread. Core's calls
    // post their results here too, so one condition variable wakes every wait.
    struct SkillManager::Shared
    {
        std::mutex mutex;
        std::condition_variable wake;
        bool running{false};
        bool canceled{false};
        QString frameCameraId;
        int framesSeen{0};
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

        // Thrown by the context to end a skill, which then returns its stages to where they were
        struct SkillStop
        {
            bool canceled{false};
            QString message;
        };

        // One run of a skill as it happened: every move the skill sent and when it finished, every
        // position it read and every frame it looked at, in steps.csv, each frame as a TIFF in
        // frames/, and the skill, its parameters and its outcome in episode.json. All times are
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

            // A move the skill sent, with the target, or the offset for move_relative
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
            Context(ScopeOneCore* core, std::shared_ptr<SkillManager::Shared> shared, Episode* episode)
                : m_core(core),
                  m_shared(std::move(shared)),
                  m_episode(episode)
            {
            }

            // A fixed frame timeout failed every skill on exposures of a second or more, so the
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
                QMetaObject::invokeMethod(m_core, [core = m_core, shared = m_shared, result, f]()
                {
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
                m_shared->frameCameraId = cameraId;
                m_shared->framesSeen = 0;
                if (!waitUntil(lock, m_frameTimeoutMs, [this]() { return m_shared->framesSeen >= 2; }))
                {
                    throw SkillStop{false, QStringLiteral("Timed out waiting for camera frame")};
                }
                ImageFrame frame = std::exchange(m_shared->frame, ImageFrame{});
                lock.unlock();
                if (m_episode) m_episode->frame(frame);
                return frame;
            }

            // Each move and read is stamped on Core's thread, where it is sent to the device
            void moveZTo(const QString& stage, double z)
            {
                const auto [timeNs, commandId] = onCore([stage, z](ScopeOneCore* core)
                {
                    // The moves belong to the skill, which is logged when it starts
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
                    throw SkillStop{false, QStringLiteral("Failed to read the focus position")};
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
                    throw SkillStop{false, QStringLiteral("Failed to read the stage position")};
                }
                if (m_episode) m_episode->position(timeNs, stage, position->x(), position->y(), {});
                return *position;
            }

            // Runs on Core's thread when the skill fails or is canceled
            void onAbort(std::function<void(ScopeOneCore*)> action) { m_abortActions.append(std::move(action)); }
            QList<std::function<void(ScopeOneCore*)>> abortActions() const { return m_abortActions; }

        private:
            // A cancel wakes every wait and ends the skill. A negative timeout waits until done.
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
                    throw SkillStop{true, QStringLiteral("Skill stopped")};
                }
                return finished;
            }

            void waitForMove(quint64 commandId, const QString& stage)
            {
                if (commandId == 0)
                {
                    throw SkillStop{false, QStringLiteral("Stage move failed")};
                }
                std::unique_lock lock(m_shared->mutex);
                waitUntil(lock, -1, [this, commandId]() { return m_shared->finishedMoves.contains(commandId); });
                m_shared->finishedMoves.remove(commandId);
                const quint64 finishedNs = m_shared->moveFinishedNs.take(commandId);
                if (m_episode) m_episode->moved(finishedNs, stage);
                if (m_shared->failedMoves.contains(commandId))
                {
                    const QString error = m_shared->failedMoves.take(commandId);
                    throw SkillStop{false, error.isEmpty() ? QStringLiteral("Stage move failed") : error};
                }
            }

            ScopeOneCore* m_core;
            std::shared_ptr<SkillManager::Shared> m_shared;
            Episode* m_episode;
            QList<std::function<void(ScopeOneCore*)>> m_abortActions;
            int m_frameTimeoutMs{kFrameMarginMs};
        };

        cv::Mat pixels(const ImageFrame& frame)
        {
            const cv::Mat view = frameMatView(frame);
            if (view.empty())
            {
                throw SkillStop{false, QStringLiteral("Unsupported frame format")};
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

        double median(cv::Mat values)
        {
            std::vector<float> list(values.begin<float>(), values.end<float>());
            const auto middle = list.begin() + static_cast<std::ptrdiff_t>(list.size() / 2);
            std::nth_element(list.begin(), middle, list.end());
            return *middle;
        }

        // Bright spots in one frame, as local maxima of the frame smoothed by a Gaussian of one pixel
        // that rise snr times the noise above the background, placed to a fraction of a pixel by the
        // centroid of the 3 x 3 pixels around each maximum. The background is the median and the
        // noise 1.4826 times the median absolute deviation, which estimate the level and the standard
        // deviation of the background without the spots. With the camera to stage transform and an XY
        // stage, each spot also gets the stage position that brings it to the image centre.
        QJsonObject findTargets(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const QString stage = parameters.value(QStringLiteral("xyStageId")).toString();
            const double snr = parameters.value(QStringLiteral("snr")).toDouble(5.0);
            const int separationPx = parameters.value(QStringLiteral("separationPx")).toInt(5);
            const int maxTargets = parameters.value(QStringLiteral("maxTargets")).toInt(20);

            context.useCamera(camera);
            const ImageFrame frame = context.frameAfterSettle(camera, 0);
            cv::Mat image;
            pixels(frame).convertTo(image, CV_32F);
            cv::GaussianBlur(image, image, cv::Size(), 1.0);
            const double background = median(image);
            const double noise = 1.4826 * median(cv::abs(image - background));
            cv::Mat dilated;
            cv::dilate(image, dilated, cv::getStructuringElement(cv::MORPH_RECT,
                                                                 cv::Size(2 * separationPx + 1, 2 * separationPx + 1)));
            struct Spot
            {
                double x;
                double y;
                double height;
            };
            std::vector<Spot> spots;
            for (int y = 0; y < image.rows; ++y)
            {
                for (int x = 0; x < image.cols; ++x)
                {
                    const float value = image.at<float>(y, x);
                    if (value == dilated.at<float>(y, x) && value - background > snr * noise
                        && x > 0 && y > 0 && x < image.cols - 1 && y < image.rows - 1)
                    {
                        double sum = 0.0;
                        double sumX = 0.0;
                        double sumY = 0.0;
                        for (int dy = -1; dy <= 1; ++dy)
                        {
                            for (int dx = -1; dx <= 1; ++dx)
                            {
                                const double weight = std::max(0.0, image.at<float>(y + dy, x + dx) - background);
                                sum += weight;
                                sumX += weight * dx;
                                sumY += weight * dy;
                            }
                        }
                        spots.push_back({x + sumX / sum, y + sumY / sum, value - background});
                    }
                }
            }
            std::sort(spots.begin(), spots.end(), [](const Spot& a, const Spot& b) { return a.height > b.height; });

            std::optional<std::array<double, 4>> affine;
            QPointF position;
            if (!stage.isEmpty())
            {
                affine = context.onCore([camera](ScopeOneCore* core) { return core->cameraStageAffine(camera); });
                position = context.readXY(stage);
            }
            QJsonArray targets;
            for (std::size_t i = 0; i < spots.size() && static_cast<int>(i) < maxTargets; ++i)
            {
                QJsonObject target{{QStringLiteral("x"), spots[i].x},
                                   {QStringLiteral("y"), spots[i].y},
                                   {QStringLiteral("height"), spots[i].height}};
                if (affine)
                {
                    const double px = spots[i].x - (frame.width - 1) / 2.0;
                    const double py = spots[i].y - (frame.height - 1) / 2.0;
                    target.insert(QStringLiteral("stageX"), position.x() + (*affine)[0] * px + (*affine)[1] * py);
                    target.insert(QStringLiteral("stageY"), position.y() + (*affine)[2] * px + (*affine)[3] * py);
                }
                targets.append(target);
            }
            return {{QStringLiteral("targets"), targets},
                    {QStringLiteral("found"), static_cast<int>(spots.size())},
                    {QStringLiteral("background"), background},
                    {QStringLiteral("noise"), noise}};
        }

        // Sweeps start z +- rangeUm/2 in stepUm steps, then the best z +- stepUm in stepUm/5 steps,
        // and ends at the z of the highest metric. No z leaves the requested range, as the objective
        // could hit the sample.
        QJsonObject autofocus(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const QString stage = parameters.value(QStringLiteral("zStageId")).toString();
            // The defaults of Micro-Manager's OughtaFocus, search range 10 um and z step 1 um
            const double rangeUm = parameters.value(QStringLiteral("rangeUm")).toDouble(10.0);
            const double stepUm = parameters.value(QStringLiteral("stepUm")).toDouble(1.0);
            const int settleMs = parameters.value(QStringLiteral("settleMs")).toInt(150);
            const int regionPx = parameters.value(QStringLiteral("regionPx")).toInt(0);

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
            const auto sweep = [&](double fromZ, double toZ, double step)
            {
                // Centred on the middle of the span, so a step wider than the span samples the middle
                // The tolerance keeps a span of whole steps from losing its last sample to rounding
                const int count = static_cast<int>(std::floor((toZ - fromZ) / step + 1e-9));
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
            sweep(lowZ, highZ, stepUm);
            sweep(std::max(lowZ, bestZ - stepUm), std::min(highZ, bestZ + stepUm), stepUm / 5.0);
            context.moveZTo(stage, bestZ);
            // A best z at the lowest or highest z sampled may not be the peak, which can lie outside the range
            const bool atEdge = bestZ == minZ || bestZ == maxZ;
            return {{QStringLiteral("z"), bestZ},
                    {QStringLiteral("metric"), bestMetric},
                    {QStringLiteral("atEdge"), atEdge},
                    {QStringLiteral("samples"), samples}};
        }

        // Takes a frame at z and one stepUm higher, asks the model for the defocus of the first and
        // moves to z - defocus, as many times as iterations. No z leaves the range around the start,
        // as the objective could hit the sample.
        QJsonObject autofocusLearned(Context& context, const QJsonObject& parameters)
        {
            const QString camera = parameters.value(QStringLiteral("cameraId")).toString();
            const QString stage = parameters.value(QStringLiteral("zStageId")).toString();
            const DefocusModel model = defocusModelLoader()(parameters.value(QStringLiteral("modelPath")).toString());
            const double stepUm = parameters.value(QStringLiteral("stepUm")).toDouble();
            const double rangeUm = parameters.value(QStringLiteral("rangeUm")).toDouble();
            const int iterations = parameters.value(QStringLiteral("iterations")).toInt(2);
            const int settleMs = parameters.value(QStringLiteral("settleMs")).toInt(150);

            context.useCamera(camera);
            const double startZ = context.readZ(stage);
            const double lowZ = startZ - rangeUm / 2.0;
            const double highZ = startZ + rangeUm / 2.0;
            context.onAbort([stage, startZ](ScopeOneCore* core) { core->moveZTo(stage, startZ); });
            double z = startZ;
            bool atLimit = false;
            QJsonArray samples;
            for (int i = 0; i < iterations; ++i)
            {
                const ImageFrame frame = context.frameAfterSettle(camera, settleMs);
                context.moveZTo(stage, z + stepUm);
                const ImageFrame higherFrame = context.frameAfterSettle(camera, settleMs);
                const double defocus = model(frame, higherFrame);
                samples.append(QJsonObject{{QStringLiteral("z"), z}, {QStringLiteral("defocus"), defocus}});
                const double target = std::clamp(z - defocus, lowZ, highZ);
                atLimit = target != z - defocus;
                z = target;
                context.moveZTo(stage, z);
            }
            return {{QStringLiteral("z"), z},
                    {QStringLiteral("atLimit"), atLimit},
                    {QStringLiteral("frames"), 2 * iterations},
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
            const int settleMs = parameters.value(QStringLiteral("settleMs")).toInt(150);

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
                throw SkillStop{false, QStringLiteral("The image did not move with the stage")};
            }
            const double largerShiftPx = std::max(std::hypot(shiftX.x, shiftX.y), std::hypot(shiftY.x, shiftY.y));
            stepUm *= std::min(window.cols, window.rows) / 4.0 / largerShiftPx;
            smallerShiftPx = measure(stepUm);
            if (returnErrorPx >= smallerShiftPx)
            {
                throw SkillStop{false, QStringLiteral("The image did not follow the stage: it moved %1 px "
                                                      "between two frames at the start position")
                                           .arg(returnErrorPx, 0, 'f', 1)};
            }
            // Pixels the image moves per micrometre of stage move, one column per stage axis
            const cv::Matx22d pixelsPerUm(shiftX.x / stepUm, shiftY.x / stepUm,
                                          shiftX.y / stepUm, shiftY.y / stepUm);
            const cv::Matx22d affine = pixelsPerUm.inv() * -1.0;
            const std::array<double, 4> values{affine(0, 0), affine(0, 1), affine(1, 0), affine(1, 1)};
            const double pixelSizeUm = std::sqrt(std::abs(cv::determinant(affine)));
            const bool stored = context.onCore([camera, values, pixelSizeUm](ScopeOneCore* core)
            {
                const ScopeOneCore::ActionScope scope;
                return core->setCameraStageAffine(camera, values)
                    && core->setCameraPixelSizeUm(camera, pixelSizeUm);
            });
            if (!stored)
            {
                throw SkillStop{false, QStringLiteral("The measured transform could not be stored")};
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
                throw SkillStop{false, QStringLiteral("Calibrate the stage first")};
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

        struct SkillParameter
        {
            QString name;
            QString type;
            bool required{false};
            bool positive{false};
            QString description;
        };

        struct SkillDefinition
        {
            QString name;
            QString description;
            QList<SkillParameter> parameters;
            QJsonObject (*run)(Context&, const QJsonObject&);
            // Offered only when Core has ONNX inference
            bool needsDefocusModel{false};
        };

        const QList<SkillDefinition>& definitions()
        {
            static const QList<SkillDefinition> list{
                {QStringLiteral("autofocus"),
                 QStringLiteral("Sweeps the focus over a range, coarse then fine, and moves to the z of the "
                                "highest normalized variance. Returns to the start z on failure."),
                 {{QStringLiteral("cameraId"), QStringLiteral("string"), false, false,
                   QStringLiteral("Camera to focus with, the first camera by default")},
                  {QStringLiteral("zStageId"), QStringLiteral("string"), false, false,
                   QStringLiteral("Z stage, the device of the Focus role by default")},
                  {QStringLiteral("rangeUm"), QStringLiteral("number"), false, true,
                   QStringLiteral("Width of the coarse sweep around the current z, in um, 10 by default")},
                  {QStringLiteral("stepUm"), QStringLiteral("number"), false, true,
                   QStringLiteral("Coarse step in um, 1 by default. The fine sweep uses a fifth of it")},
                  {QStringLiteral("settleMs"), QStringLiteral("integer"), false, false,
                   QStringLiteral("Wait after each move before a frame is taken, 150 by default")},
                  {QStringLiteral("regionPx"), QStringLiteral("integer"), false, false,
                   QStringLiteral("Side of a square at the image centre the metric is taken in, the whole "
                                  "frame by default, so that a target brought to the centre is focused")}},
                 autofocus},
                {QStringLiteral("autofocus_learned"),
                 QStringLiteral("Focuses with a learned model in a few frames: takes a frame at z and one stepUm "
                                "higher, moves to z minus the defocus the model tells, and repeats. The model is "
                                "an ONNX file with one input [1, 2, height, width] of float32, the two frames each "
                                "divided by its mean, and one output, the defocus z - z_focus of the first frame "
                                "in um. Returns to the start z on failure."),
                 {{QStringLiteral("cameraId"), QStringLiteral("string"), false, false,
                   QStringLiteral("Camera to focus with, the first camera by default")},
                  {QStringLiteral("zStageId"), QStringLiteral("string"), false, false,
                   QStringLiteral("Z stage, the device of the Focus role by default")},
                  {QStringLiteral("modelPath"), QStringLiteral("string"), true, false, QStringLiteral("ONNX model file")},
                  {QStringLiteral("stepUm"), QStringLiteral("number"), true, true,
                   QStringLiteral("Z step between the two frames, in um, the one the model was trained with")},
                  {QStringLiteral("rangeUm"), QStringLiteral("number"), true, true,
                   QStringLiteral("Width of the range around the start z that no move leaves, in um")},
                  {QStringLiteral("iterations"), QStringLiteral("integer"), false, true,
                   QStringLiteral("Predictions and moves, 2 by default")},
                  {QStringLiteral("settleMs"), QStringLiteral("integer"), false, false,
                   QStringLiteral("Wait after each move before a frame is taken, 150 by default")}},
                 autofocusLearned,
                 true},
                {QStringLiteral("calibrate_stage"),
                 QStringLiteral("Moves the XY stage in x and in y, from 1 um up to a step that shifts the image "
                                "a quarter of the frame, measures the image shift and stores the camera to stage "
                                "transform and the pixel size of the camera"),
                 {{QStringLiteral("cameraId"), QStringLiteral("string"), false, false,
                   QStringLiteral("Camera to calibrate, the first camera by default")},
                  {QStringLiteral("xyStageId"), QStringLiteral("string"), false, false,
                   QStringLiteral("XY stage, the device of the XYStage role by default")},
                  {QStringLiteral("settleMs"), QStringLiteral("integer"), false, false,
                   QStringLiteral("Wait after each move before a frame is taken, 150 by default")}},
                 calibrateStage},
                {QStringLiteral("find_targets"),
                 QStringLiteral("Finds bright spots in one frame, brightest first, as local maxima that rise snr "
                                "times the noise above the background. After calibrate_stage, "
                                "each target also gets stageX and stageY, the stage position that centres it."),
                 {{QStringLiteral("cameraId"), QStringLiteral("string"), false, false,
                   QStringLiteral("Camera to look with, the first camera by default")},
                  {QStringLiteral("xyStageId"), QStringLiteral("string"), false, false,
                   QStringLiteral("XY stage for the stage positions of the targets, the device of the XYStage role by default")},
                  {QStringLiteral("snr"), QStringLiteral("number"), false, true,
                   QStringLiteral("Height above the background in noise standard deviations, 5 by default")},
                  {QStringLiteral("separationPx"), QStringLiteral("integer"), false, true,
                   QStringLiteral("Smallest distance between two targets in pixels, 5 by default")},
                  {QStringLiteral("maxTargets"), QStringLiteral("integer"), false, true,
                   QStringLiteral("Most targets returned, 20 by default")}},
                 findTargets},
                {QStringLiteral("center"),
                 QStringLiteral("Moves the XY stage so that a pixel of the camera frame comes to the centre. "
                                "Needs calibrate_stage first."),
                 {{QStringLiteral("cameraId"), QStringLiteral("string"), false, false,
                   QStringLiteral("Camera of the pixel, the first camera by default")},
                  {QStringLiteral("xyStageId"), QStringLiteral("string"), false, false,
                   QStringLiteral("XY stage, the device of the XYStage role by default")},
                  {QStringLiteral("x"), QStringLiteral("number"), true, false, QStringLiteral("Pixel column")},
                  {QStringLiteral("y"), QStringLiteral("number"), true, false, QStringLiteral("Pixel row")}},
                 center},
            };
            return list;
        }

        QString checkParameters(const SkillDefinition& skill, const QJsonObject& parameters)
        {
            for (const SkillParameter& parameter : skill.parameters)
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
                const bool valid = parameter.type == QStringLiteral("string")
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

    SkillManager::SkillManager(ScopeOneCore* core, QObject* parent)
        : QObject(parent),
          m_core(core),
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
            if (++shared->framesSeen >= 2)
            {
                shared->frame = frame;
                shared->frameCameraId.clear();
                shared->wake.notify_all();
            }
        }, Qt::DirectConnection);
        // A move can finish before the skill thread knows its id, so every finished id is kept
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

    QJsonArray SkillManager::skills()
    {
        QJsonArray skills;
        for (const SkillDefinition& skill : definitions())
        {
            if (skill.needsDefocusModel && !defocusModelLoader())
            {
                continue;
            }
            QJsonArray parameters;
            for (const SkillParameter& parameter : skill.parameters)
            {
                parameters.append(QJsonObject{{QStringLiteral("name"), parameter.name},
                                              {QStringLiteral("type"), parameter.type},
                                              {QStringLiteral("required"), parameter.required},
                                              {QStringLiteral("description"), parameter.description}});
            }
            skills.append(QJsonObject{{QStringLiteral("name"), skill.name},
                                      {QStringLiteral("description"), skill.description},
                                      {QStringLiteral("parameters"), parameters}});
        }
        return skills;
    }

    bool SkillManager::start(const QString& name, const QJsonObject& requestParameters, QString* errorMessage)
    {
        const QList<SkillDefinition>& skills = definitions();
        const auto skill = std::find_if(skills.begin(), skills.end(), [&name](const SkillDefinition& definition)
        {
            return definition.name == name && (!definition.needsDefocusModel || defocusModelLoader());
        });
        if (skill == skills.end())
        {
            if (errorMessage) *errorMessage = QStringLiteral("Unknown skill %1").arg(name);
            return false;
        }
        // Core trims camera and device ids, so an untrimmed id would never match a frame
        QJsonObject parameters = requestParameters;
        for (const SkillParameter& parameter : skill->parameters)
        {
            if (parameter.type == QStringLiteral("string") && parameters.contains(parameter.name))
            {
                parameters.insert(parameter.name, parameters.value(parameter.name).toString().trimmed());
            }
        }
        // A device left out is the one of its role, as Micro-Manager uses the core's default camera and stages
        const QHash<QString, QString> defaults{{QStringLiteral("cameraId"), m_core->cameraIds().value(0)},
                                               {QStringLiteral("xyStageId"), m_core->currentXYStageDevice()},
                                               {QStringLiteral("zStageId"), m_core->currentFocusDevice()}};
        for (const SkillParameter& parameter : skill->parameters)
        {
            if (defaults.contains(parameter.name) && parameters.value(parameter.name).toString().isEmpty())
            {
                parameters.insert(parameter.name, defaults.value(parameter.name));
            }
        }
        const QString error = checkParameters(*skill, parameters);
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
            m_shared->frameCameraId.clear();
            m_shared->finishedMoves.clear();
            m_shared->failedMoves.clear();
            m_shared->moveFinishedNs.clear();
        }
        // An episode folder is named by the local time the skill starts and the skill
        std::shared_ptr<Episode> episode;
        const QString episodeDirectory = m_core->episodeDirectory();
        if (!episodeDirectory.isEmpty())
        {
            episode = std::make_shared<Episode>(QDir(episodeDirectory).filePath(
                QStringLiteral("%1_%2").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz")), name)));
        }
        m_status = ScopeOneCore::SkillStatus{};
        m_status.state = ScopeOneCore::SkillState::Running;
        m_status.skill = name;
        m_status.message = QStringLiteral("Running %1").arg(name);
        m_status.episode = episode ? episode->folder() : QString();
        m_thread = std::thread([this, shared = m_shared, run = skill->run, name, parameters, episode]()
        {
            const quint64 startNs = timestampNs();
            Context context(m_core, shared, episode.get());
            ScopeOneCore::SkillStatus status;
            status.skill = name;
            status.episode = episode ? episode->folder() : QString();
            try
            {
                status.result = run(context, parameters);
                status.state = ScopeOneCore::SkillState::Completed;
                status.message = QStringLiteral("%1 complete").arg(name);
            }
            catch (const SkillStop& stop)
            {
                status.state = stop.canceled ? ScopeOneCore::SkillState::Canceled
                                             : ScopeOneCore::SkillState::Failed;
                status.message = stop.message;
            }
            // An OpenCV or ONNX Runtime error leaving the thread would end the process, for example
            // frames that changed size between two steps or a model file that does not load
            catch (const std::exception& error)
            {
                status.state = ScopeOneCore::SkillState::Failed;
                status.message = QString::fromStdString(error.what());
            }
            {
                const std::lock_guard lock(shared->mutex);
                shared->running = false;
                shared->frameCameraId.clear();
            }
            if (episode)
            {
                episode->finish({{QStringLiteral("skill"), name},
                                 {QStringLiteral("parameters"), parameters},
                                 {QStringLiteral("state"), ScopeOneCore::skillStateName(status.state)},
                                 {QStringLiteral("message"), status.message},
                                 {QStringLiteral("result"), status.result},
                                 {QStringLiteral("startNs"), QString::number(startNs)},
                                 {QStringLiteral("endNs"), QString::number(timestampNs())},
                                 {QStringLiteral("clock"), QStringLiteral("nanoseconds since the Unix epoch, system clock")}});
            }
            QMetaObject::invokeMethod(this, [this, status, abortActions = context.abortActions()]()
            {
                m_thread.join();
                {
                    const ScopeOneCore::ActionScope scope;
                    if (status.state != ScopeOneCore::SkillState::Completed)
                    {
                        for (const auto& action : abortActions)
                        {
                            action(m_core);
                        }
                    }
                    if (m_startedPreview)
                    {
                        m_core->stopPreview(m_cameraId);
                    }
                }
                m_startedPreview = false;
                m_status = status;
                emit finished(m_status);
            }, Qt::QueuedConnection);
        });
        return true;
    }

    void SkillManager::cancel()
    {
        const std::lock_guard lock(m_shared->mutex);
        m_shared->canceled = true;
        m_shared->wake.notify_all();
    }

    void SkillManager::shutdown()
    {
        cancel();
        if (m_thread.joinable())
        {
            m_thread.join();
        }
    }
}
