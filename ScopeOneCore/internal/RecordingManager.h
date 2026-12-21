#pragma once

#include "scopeone/ScopeOneCore.h"
#include "internal/MDAManager.h"
#include <QElapsedTimer>
#include <QHash>
#include <QPointF>
#include <QSet>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>
#include <atomic>
#include <optional>
#include <utility>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace scopeone::core::internal
{
    using scopeone::core::RecordingFormat;
    using scopeone::core::ExperimentPlan;
    using scopeone::core::ExperimentRunState;
    using scopeone::core::ImageFrame;
    using scopeone::core::kRecordingPhaseIdle;
    using RecordingSessionData = scopeone::core::ScopeOneCore::RecordingSessionData;
    using RecordingWriterPhase = scopeone::core::ScopeOneCore::RecordingWriterPhase;
    using RecordingWriterStatus = scopeone::core::ScopeOneCore::RecordingWriterStatus;

    class RecordingManager : public QObject
    {
        Q_OBJECT

    public:
        explicit RecordingManager(QObject* parent = nullptr);
        ~RecordingManager() override;

        void setHardwareRuntime(HardwareRuntime* hardwareRuntime) { m_hardwareRuntime = hardwareRuntime; }
        void setLatestFrameFetcher(std::function<bool(const QString&, ImageFrame&)> fetcher)
        {
            m_latestFrameFetcher = std::move(fetcher);
        }

        void setSessionPreparationCallback(std::function<void(RecordingSessionData&)> callback)
        {
            m_sessionPreparationCallback = std::move(callback);
        }

        // The hook the MDA runs that start from now on call at each event, or none
        void setMdaHook(MDAHook hook) { m_mdaHook = std::move(hook); }

        bool start(const ExperimentPlan& requestedPlan,
                   const QStringList& activeCameraIds,
                   const QJsonObject& deviceProperties,
                   const QHash<QString, double>& cameraPixelSizesUm,
                   const QHash<QString, CameraSettings>& cameraSettings);
        void stop();
        // A running sequence stops and leaves the stages and the channel where they are; the recording
        // stops with stop
        void haltSequence();
        // Holds a running sequence before its next event; the start times of the later events move
        // by the time the pause lasted
        void setPaused(bool paused);
        bool isPaused() const;
        // Whether the running recording takes its images event by event, which can pause
        bool runsSequence() const { return m_captureState.isRecording && m_mdaState.usingMda; }
        void shutdown();
        void setRecordedMaxBytes(qint64 bytes);
        qint64 recordedMaxBytes() const;

        // The next recording of live frames starts with up to this many frames from before it, out
        // of the pre-trigger buffer. It applies to that one recording only.
        void setNextPreTriggerFrames(int count) { m_nextPreTriggerFrames = count; }
        int nextPreTriggerFrames() const { return m_nextPreTriggerFrames; }
        bool isRecording() const { return m_captureState.isRecording; }
        // The cameras whose live frames the running recording takes; an MDA recording takes its own
        QStringList liveRecordingCameraIds() const
        {
            return m_captureState.isRecording && !m_mdaState.usingMda ? m_captureState.activeCameraIds : QStringList{};
        }
        bool isFinalizing() const { return m_completionPending; }
        // The last frame a camera took at a position of the plan in the running or the last
        // recording, as Micro-Manager shows each position of a running acquisition
        ImageFrame positionFrame(const QString& cameraId, int positionIndex) const
        {
            return m_positionFrames.value({cameraId, positionIndex});
        }

        void onRawFramesReady(const QList<ImageFrame>& frames);
        void onFrameDeliveryFailed(const QString& errorMessage, quint64 droppedFrames);

        static QString saveSessionToDisk(
            const std::shared_ptr<RecordingSessionData>& session,
            const std::shared_ptr<RecordingSessionData>& sourceSession = {});

    signals:
        void mdaRawFrameReady(const scopeone::core::ImageFrame& frame);
        // A frame a sequence took, also one it does not record; exposureMs is the exposure the event
        // set, 0 when it left the camera's own
        void mdaFrameExposed(const QString& cameraId, double exposureMs);
        void progressChanged(int phase,
                             qint64 frameCurrent,
                             qint64 frameTarget,
                             int burstCurrent,
                             int burstTarget,
                             qint64 waitRemainingMs,
                             int mdaTimeIndex,
                             int mdaTimeCount,
                             int mdaZIndex,
                             int mdaZCount,
                             int mdaPositionIndex,
                             int mdaPositionCount,
                             bool hasXY,
                             double x,
                             double y,
                             bool hasZ,
                             double z);
        void writerStatusChanged(const RecordingWriterStatus& status);
        void recordingStateChanged(bool isRecording);
        void recordingStopped(const std::shared_ptr<RecordingSessionData>& session);
        // Every event of one time point of an MDA run has finished, in whatever order the plan
        // takes them
        void timePointFinished(int timeIndex, int timeCount);

    private:
        struct FramePacket
        {
            enum class Source
            {
                PreviewStream,
                Mda
            };

            ImageFrame frame;
            Source source{Source::PreviewStream};
            AcquisitionEvent event;
            bool hasEvent{false};
        };

        struct WriteTask;
        struct CameraOutput;

        struct WriterState
        {
            size_t recordedMaxBytes{16ull * 1024 * 1024 * 1024};
            size_t pendingWriteBytes{0};
            QHash<QString, std::shared_ptr<CameraOutput>> cameraOutputs;
            mutable std::mutex writeMutex;
            QString writerError;
            RecordingWriterStatus status;
        };

        struct CaptureState
        {
            QStringList activeCameraIds;
            QHash<QString, quint64> lastFrameIndex;
            // The cameras whose frames queued before the recording began are not part of it
            QSet<QString> awaitingFrameBarrier;
            QHash<QString, qint64> framesCapturedThisBurst;
            QHash<QString, qint64> framesCapturedTotal;
            bool isRecording{false};
            bool waitingBetweenBursts{false};
            int currentBurst{0};
            int targetBursts{0};
            int framesPerBurst{0};
            bool burstMode{false};
            double burstIntervalMs{0.0};
            QElapsedTimer elapsedTimer;
            qint64 lastBurstEndMs{0};
            int phase{kRecordingPhaseIdle};
            RecordingFormat format{RecordingFormat::OmeTiff};
            bool streamToDisk{true};
            bool enableCompression{false};
            int compressionLevel{6};
            bool enablePyramid{false};
            quint64 generation{0};
        };

        struct MdaState
        {
            MDAManager* manager{nullptr};
            bool usingMda{false};
            QString cameraId;
            quint64 frameIndex{0};
            int burstsRemaining{0};
            ExperimentPlan plan;
            AcquisitionEvent lastEvent{};
            bool hasLastEvent{false};
            // Events of the running burst and how many of them finished
            qint64 eventsThisBurst{0};
            qint64 eventsDone{0};
            // Events of each time point of the running burst that have not finished yet
            QHash<int, int> eventsLeftPerTimePoint;
            // The hook taken when the recording started, for all of its bursts
            MDAHook hook;
            // The start times of the events of every burst count from here
            MDAManager::Clock::time_point origin;
            // How the recording ends once the running sequence has stopped
            std::optional<std::pair<ExperimentRunState, QString>> pendingFinish;
            // From the start of a burst until its end signal arrives. The worker stops running before
            // its last queued outputs arrive, so a stop that read isRunning ended the recording and
            // dropped them.
            bool sequenceRunning{false};
        };

        bool buildCapturePlan(const ExperimentPlan& requestedPlan,
                              const QStringList& activeCameraIds,
                              ExperimentPlan& plan,
                              QString& errorMessage) const;
        void resetCaptureState(const ExperimentPlan& plan);
        void resetSessionState(const ExperimentPlan& plan,
                               const QJsonObject& deviceProperties,
                               const QHash<QString, double>& cameraPixelSizesUm,
                               const QHash<QString, CameraSettings>& cameraSettings);
        void finalizeActiveSession(ExperimentRunState state, const QString& errorMessage);
        void finishRecording(ExperimentRunState state, const QString& errorMessage = QString());
        // The end of a sequence ends the recording as it reports, or as a stop asked for meanwhile
        void finishAfterSequence(ExperimentRunState state, const QString& errorMessage = QString());
        // Counts an event that finished or that a hook skipped toward its time point
        void countMdaEvent(const AcquisitionEvent& event);
        void completeRecording(ExperimentRunState state,
                               const QString& errorMessage,
                               const std::shared_ptr<RecordingSessionData>& session);
        void publishRecordingStopped(const std::shared_ptr<RecordingSessionData>& session);
        static bool writeSessionDocument(const RecordingSessionData& session,
                                         QString& errorMessage);
        void appendPreviewEventRecord(const ImageFrame& frame,
                                      const AcquisitionEvent& event);
        void primeLastFrameIndices();
        void emitProgress(bool force = false);
        bool startStreamingOutputs(const ExperimentPlan& plan);
        void stopStreamingOutputs(bool applyOutputManifest = false);
        void checkWriterFinalization();
        QList<std::shared_ptr<CameraOutput>> writerOutputsSnapshot() const;
        void requestWriterStop();
        void writerLoop(const std::shared_ptr<CameraOutput>& output, quint64 generation);
        bool writeTask(CameraOutput& output, const WriteTask& task, QString& errorMessage);
        void markWriterStatusDirty();
        void emitWriterStatus();
        void setWriterStatus(RecordingWriterPhase phase, const QString& errorMessage = QString());
        QString writerErrorSnapshot() const;
        void setWriterError(const QString& errorMessage);
        static QString updateSessionResult(RecordingSessionData& session,
                                           const QString& result,
                                           bool saved);
        bool enqueueFrame(const ImageFrame& frame,
                          const AcquisitionEvent* event = nullptr);
        bool shouldAcceptFrame(const FramePacket& packet) const;

        void ingestFrame(const FramePacket& packet);
        void handleMdaOutput(const MDAOutput& output);
        bool startMdaCapture(QString* errorMessage = nullptr);
        bool startMdaRun(QString* errorMessage = nullptr);

        bool allCamerasReachedTarget() const;
        void advanceBurstStateIfNeeded();

        HardwareRuntime* m_hardwareRuntime{nullptr};
        std::function<bool(const QString&, ImageFrame&)> m_latestFrameFetcher;
        int m_nextPreTriggerFrames{0};
        std::function<void(RecordingSessionData&)> m_sessionPreparationCallback;
        MDAHook m_mdaHook;

        std::shared_ptr<RecordingSessionData> m_activeSession;
        QHash<QPair<QString, int>, ImageFrame> m_positionFrames;
        // The XY stage position when the recording started, written with the frames whose event
        // does not move the stage, as Micro-Manager records the stage position of every image
        std::optional<QPointF> m_startXY;
        WriterState m_writerState;
        CaptureState m_captureState;
        MdaState m_mdaState;
        QElapsedTimer m_progressPublishTimer;
        QTimer m_writerStatusTimer;
        std::atomic_bool m_writerStatusDirty{false};
        bool m_completionPending{false};
        std::function<void()> m_writerFinalizationCompletion;
        QStringList m_incompleteOutputPaths;
        QThreadPool m_finalizationThreadPool;
    };
}
