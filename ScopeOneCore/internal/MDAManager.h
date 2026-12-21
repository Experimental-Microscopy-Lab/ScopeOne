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

        void setHardwareRuntime(HardwareRuntime* hardwareRuntime);
        // Without a hook the events run without hook points
        // run names the sequence in the action log, which records each of its device writes.
        // The start times of the events count from origin, which is kept over the bursts of an
        // experiment.
        // With moreBursts the state at the start and the focus corrections are kept for the next
        // burst and nothing is put back after a burst that completes, as Micro-Manager restores
        // once at the end of the acquisition. Each burst read the focus again, so a relative stack
        // followed the last plane of the burst before.
        bool start(const QList<AcquisitionEvent>& events, MDAHook hook, const QString& run,
                   Clock::time_point origin, bool moreBursts);
        // Puts back the state kept for a next burst that will not run
        void restoreKeptState();
        // The time paused since the last call, by which the next burst starts later
        Clock::duration takePausedTime();
        void requestCancel();
        // Cancels and leaves the stages and the channel where the sequence stopped them, for a halt
        void requestHalt();
        void cancelAndWait();
        // As in pymmcore-plus a pause holds before the next event and the start times move by the
        // time it lasted. An event or a hardware sequence that runs finishes first.
        void setPaused(bool paused);
        bool isPaused() const { return m_paused.load(); }

    signals:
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
        bool openShutter(const AcquisitionEvent& event, SequenceState& state, QString* errorMessage);
        bool closeShutter(const AcquisitionEvent& event, SequenceState& state, QString* errorMessage);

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
        bool captureCameras(const AcquisitionEvent& event,
                            MDAOutput& output,
                            QString* errorMessage);
        bool setExposure(const QStringList& cameraIds,
                         double exposureMs,
                         QString* errorMessage);
        bool moveXY(double x, double y, QString* errorMessage);
        bool moveZ(double z, QString* errorMessage);
        // Waits until the start time of the event and while the sequence is paused. False when
        // the sequence was canceled meanwhile.
        bool waitForEvent(const AcquisitionEvent& event);
        void runSequence(QList<AcquisitionEvent> events, const MDAHook& hook);

        HardwareRuntime* m_hardwareRuntime{nullptr};
        QThreadPool m_threadPool;
        std::atomic<bool> m_running{false};
        std::atomic<bool> m_cancelRequested{false};
        std::atomic<bool> m_halted{false};
        std::atomic<bool> m_paused{false};
        // The clock of the start times, moved by each pause and by a reset of the clock
        Clock::time_point m_origin;
        Clock::duration m_pausedTime{};
        bool m_moreBursts{false};
        SequenceState m_state;
        bool m_stateKept{false};
    };
}

Q_DECLARE_METATYPE(scopeone::core::internal::MDAOutput)
