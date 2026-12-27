#pragma once

#include <QHash>
#include <QMap>
#include <QMetaType>
#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QtGlobal>
#include <atomic>
#include <chrono>
#include <functional>
#include <vector>
#include "internal/HardwareRuntime.h"
#include "scopeone/ExperimentDocument.h"
#include "scopeone/AcquisitionHook.h"

namespace scopeone::core::internal
{
    struct MDAOutput
    {
        AcquisitionEvent event;
        QMap<QString, ImageFrame> frames;
        // The exposure each camera had for its frame, also when the event names none
        QHash<QString, double> exposuresMs;
        quint64 startedTimestampNs{0};
        quint64 completedTimestampNs{0};
        bool succeeded{false};
        QString errorMessage;
    };

    // Asks a client at one hook point of an event and waits for the reply on the acquisition
    // thread. canceled is checked while waiting.
    using MDAHook = std::function<HookReply(HookPoint point,
                                            const MDAOutput& output,
                                            const std::function<bool()>& canceled)>;

    // Runs the events of one sequence in the way of the acquisition engines of Micro-Manager and
    // pymmcore-plus: each event waits for its start time, sets up the hardware, runs the autofocus
    // and takes its images, events that the hardware can time run in one camera sequence, and the
    // hardware is put back as it was at the end
    class MDAManager : public QObject
    {
        Q_OBJECT

    public:
        using Clock = std::chrono::steady_clock;

        explicit MDAManager(QObject* parent = nullptr);
        ~MDAManager() override;

        bool isRunning() const { return m_running.load(); }

        // The events of one burst, built on the acquisition thread, as those of a large plan take long
        using BurstEvents = std::function<QList<AcquisitionEvent>(int burst, QString* errorMessage)>;

        void setHardwareRuntime(HardwareRuntime* hardwareRuntime);
        // Without a hook the events run without hook points.
        // run names the sequence in the action log, which records each of its device writes.
        // All bursts are one run with one clock: the start times of their events count from the start,
        // the state at the start and the focus corrections hold for every burst, and the hardware is
        // put back once at the end, as in Micro-Manager. A burst run on its own, with the wait outside
        // the run, was neither paused nor halted nor canceled between two bursts.
        bool start(int burstCount, BurstEvents burstEvents, MDAHook hook, const QString& run);
        // After a halt the stages and the channel stay where the sequence stopped them
        void requestCancel();
        void cancelAndWait();
        // As in pymmcore-plus a pause holds before the next event and the start times move by the
        // time it lasted. An event or a hardware sequence that runs finishes first.
        void setPaused(bool paused);
        bool isPaused() const { return m_paused.load(); }

    signals:
        // The events of each time point of the burst, sent when its first event is due
        void burstStarted(int burst, const QHash<int, int>& eventsPerTimePoint);
        // The next burst starts after waitMs
        void burstFinished(qint64 waitMs);
        void eventFinished(const scopeone::core::internal::MDAOutput& output);
        // A hook reply skipped the event of the output, which takes no images
        void eventSkipped(const scopeone::core::internal::MDAOutput& output);
        void sequenceFinished();
        void sequenceCanceled();
        // A hook reply stopped the sequence early
        void sequenceStopped();
        void sequenceError(const QString& message);

    private:
        // What the hardware was last set to during one sequence, so that unchanged
        // settings are not applied again, and what it was before, so it can be put back
        struct SequenceState
        {
            QString channelGroup;
            QString channelPreset;
            bool channelChanged{false};
            // The light the sample got up to the images this run has taken, as Core counts them later
            double lightExposureS{0.0};
            bool exposureKnown{false};
            double exposureMs{0.0};
            QStringList exposureCameras;
            bool xyKnown{false};
            double x{0.0};
            double y{0.0};
            bool zKnown{false};
            double z{0.0};
            bool hasInitialXY{false};
            double initialX{0.0};
            double initialY{0.0};
            bool hasInitialZ{false};
            double initialZ{0.0};
            // Whether the sequence moved the stage, which then goes back at the end
            bool xyMoved{false};
            bool zMoved{false};
            // Whether it went to more than one XY position, and to a Z that an event gave
            bool severalXY{false};
            bool givenZ{false};
            // Events without Z of their own take their offsets from the focus at the start
            bool usesOffsets{false};
            // Distance the autofocus moved the focus at each position, which every later Z of the
            // position follows, as pymmcore-plus keeps a Z correction per position
            QHash<int, double> focusShift;
            QHash<QString, double> initialExposures;
            // The values before the sequence of the device properties that the channel presets
            // set, and the preset of each group, as Micro-Manager puts back the changed properties
            std::vector<ConfigSetting> initialProperties;
            QHash<QString, QString> initialPresets;
            // The sequence drives the shutter, with the automatic shutter off, when the core
            // drove it before
            bool holdShutter{false};
            bool shutterOpen{false};
            bool initialAutoShutter{true};
            bool continuousFocusEnabled{false};
            bool continuousFocusLocked{false};
            // The settings of each channel preset, read once
            QHash<QString, std::vector<ConfigSetting>> presetSettings;
            bool reportedSequence{false};
        };

        // The events from first on that run in one hardware sequence, with the focus positions
        // and property values the hardware steps through, or 1 when the event runs on its own
        int sequenceLength(const QList<AcquisitionEvent>& events,
                           int first,
                           SequenceState& state,
                           std::vector<double>& focusPositions,
                           std::vector<PropertySequence>& properties);
        bool execSequence(const QList<AcquisitionEvent>& events,
                          int first,
                          int count,
                          const std::vector<double>& focusPositions,
                          const std::vector<PropertySequence>& properties,
                          SequenceState& state,
                          QList<MDAOutput>& outputs,
                          QString* errorMessage);
        const std::vector<ConfigSetting>& presetSettings(SequenceState& state,
                                                         const QString& group,
                                                         const QString& preset) const;
        // Where the focus goes for an event, and whether it goes anywhere
        bool needsFocus(const AcquisitionEvent& event, const SequenceState& state) const;
        double focusTarget(const AcquisitionEvent& event, const SequenceState& state) const;
        // The focus position the Z of the event is measured from, where the autofocus runs
        double focusReference(const AcquisitionEvent& event, const SequenceState& state) const;

        void runAutofocus(const AcquisitionEvent& event, SequenceState& state);
        bool openShutter(SequenceState& state, QString* errorMessage);
        bool closeShutter(SequenceState& state, QString* errorMessage);

        bool captureInitialState(const QList<AcquisitionEvent>& events, bool hooked, SequenceState& state,
                                 QString* errorMessage);
        bool applyHookChanges(AcquisitionEvent& event,
                              const HookReply& reply,
                              const SequenceState& state,
                              QString* errorMessage) const;
        void restoreInitialState(SequenceState& state);
        void restoreStages(const SequenceState& state);
        bool setupEvent(const AcquisitionEvent& event, SequenceState& state, QString* errorMessage);
        bool applyChannel(const AcquisitionEvent& event, SequenceState& state, QString* errorMessage);
        bool setExposure(const QStringList& cameraIds,
                         double exposureMs,
                         QString* errorMessage);
        bool moveXY(double x, double y, QString* errorMessage);
        bool moveZ(double z, QString* errorMessage);
        bool canceled() const;
        // Waits until the start time of the event and while the sequence is paused, with the shutter
        // closed. False when the sequence was canceled meanwhile or the shutter did not close.
        bool waitForEvent(const AcquisitionEvent& event, SequenceState& state, QString* errorMessage);
        void runBursts(int burstCount, const BurstEvents& burstEvents, const MDAHook& hook);
        using EndSignal = void (MDAManager::*)();
        // False when the burst ended the sequence, with an error or with the signal of the end
        bool runBurst(const QList<AcquisitionEvent>& events, const MDAHook& hook, SequenceState& state,
                      EndSignal* end, QString* errorMessage);

        HardwareRuntime* m_hardwareRuntime{nullptr};
        QThreadPool m_threadPool;
        std::atomic<bool> m_running{false};
        std::atomic<bool> m_cancelRequested{false};
        std::atomic<bool> m_paused{false};
        // Where the start times of all bursts count from, moved by each pause
        Clock::time_point m_start;
        // The same for the running burst, also moved by a reset of the clock
        Clock::time_point m_origin;
    };
}

Q_DECLARE_METATYPE(scopeone::core::internal::MDAOutput)
