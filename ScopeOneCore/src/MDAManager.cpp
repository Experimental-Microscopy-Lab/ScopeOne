#include "internal/MDAManager.h"
#include "scopeone/Clock.h"

#include "internal/HardwareRuntime.h"
#include "scopeone/ConfigSetting.h"

#include <QDebug>
#include <QThread>
#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>
#include <vector>

namespace scopeone::core::internal
{
    namespace
    {
        // Tries of the autofocus before an event goes on without it, as max_retries of useq-schema
        constexpr int kAutofocusTries = 3;
    }

    // Creates the MDA manager and registers queued signal types
    MDAManager::MDAManager(QObject* parent)
        : QObject(parent)
    {
        qRegisterMetaType<scopeone::core::internal::MDAOutput>("scopeone::core::internal::MDAOutput");
        m_threadPool.setMaxThreadCount(1);
    }

    // Cancels and joins the acquisition worker before teardown
    MDAManager::~MDAManager()
    {
        cancelAndWait();
    }

    // Connects MDA capture to the cameras
    void MDAManager::setHardwareRuntime(HardwareRuntime* hardwareRuntime)
    {
        m_hardwareRuntime = hardwareRuntime;
    }

    // Starts the bursts of one immutable plan
    bool MDAManager::start(int burstCount, BurstEvents burstEvents, MDAHook hook, const QString& run)
    {
        if (m_running.exchange(true))
        {
            emit sequenceError(QStringLiteral("MDA already running"));
            return false;
        }

        m_cancelRequested.store(false);
        // The pause of a canceled run went on into the next one
        m_paused.store(false);
        m_start = Clock::now();
        m_threadPool.start([this, burstCount, burstEvents = std::move(burstEvents), hook = std::move(hook),
                            run = m_hardwareRuntime->newRun(run)]()
        {
            const HardwareRuntime::RunContext runContext(run);
            // Given back in restoreInitialState, before the sequence reports its end. The preview
            // that ran before may have left the shutter open, and its stop no longer closes it
            // once the sequence holds the shutter, so the sequence starts with it closed.
            m_hardwareRuntime->setShutterHeldByAcquisition(true);
            if (m_hardwareRuntime->autoShutter())
            {
                m_hardwareRuntime->setDefaultShutterOpen(false);
            }
            runBursts(burstCount, burstEvents, hook);
        });
        return true;
    }

    // Requests cancellation for the active MDA run
    void MDAManager::requestCancel()
    {
        m_cancelRequested.store(true);
    }

    // Cancels and joins the active acquisition worker
    void MDAManager::cancelAndWait()
    {
        requestCancel();
        m_threadPool.waitForDone();
    }

    void MDAManager::setPaused(bool paused)
    {
        m_paused.store(paused);
    }

    // On the acquisition thread. A halt refuses the writes of the run before the cancel it sends arrives.
    bool MDAManager::canceled() const
    {
        return m_cancelRequested.load() || m_hardwareRuntime->runHalted();
    }

    bool MDAManager::waitForEvent(const AcquisitionEvent& event, SequenceState& state, QString* errorMessage)
    {
        // The time series of each position starts its clock at its first event
        if (event.resetClock)
        {
            m_origin = Clock::now() - std::chrono::milliseconds(event.minimumStartTimeMs);
        }
        for (;;)
        {
            if (canceled())
            {
                return false;
            }
            if (m_paused.load())
            {
                // A pause inside a block that keeps the shutter open lit the sample until it ended
                if (!closeShutter(state, errorMessage))
                {
                    return false;
                }
                const Clock::time_point pausedAt = Clock::now();
                QThread::msleep(10);
                const Clock::duration paused = Clock::now() - pausedAt;
                m_origin += paused;
                m_start += paused;
                continue;
            }
            const auto remaining = m_origin + std::chrono::milliseconds(event.minimumStartTimeMs) - Clock::now();
            if (remaining <= Clock::duration::zero())
            {
                return true;
            }
            QThread::msleep(static_cast<unsigned long>(std::clamp<long long>(
                std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count(), 1, 5)));
        }
    }

    // Runs the bursts and puts the hardware back before it reports the end
    void MDAManager::runBursts(int burstCount, const BurstEvents& burstEvents, const MDAHook& hook)
    {
        SequenceState state;
        state.lightExposureS = m_hardwareRuntime->lightExposureS();
        QString errorMessage;
        EndSignal end = &MDAManager::sequenceFinished;
        for (int burst = 0; burst < burstCount; ++burst)
        {
            const QList<AcquisitionEvent> events = burstEvents(burst, &errorMessage);
            if (events.isEmpty())
            {
                if (errorMessage.isEmpty()) errorMessage = QStringLiteral("MDA event list is empty");
                break;
            }
            m_origin = m_start;
            if (burst == 0)
            {
                if (!captureInitialState(events, static_cast<bool>(hook), state, &errorMessage))
                {
                    break;
                }
            }
            else
            {
                emit burstFinished(std::max<qint64>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                    m_origin + std::chrono::milliseconds(events.constFirst().minimumStartTimeMs) - Clock::now()).count()));
                // The stages, channel and exposure may have been changed between the bursts
                state.channelGroup.clear();
                state.channelPreset.clear();
                state.exposureKnown = false;
                state.xyKnown = false;
                state.zKnown = false;
            }
            if (!waitForEvent(events.constFirst(), state, &errorMessage))
            {
                end = &MDAManager::sequenceCanceled;
                break;
            }
            QHash<int, int> eventsPerTimePoint;
            for (const AcquisitionEvent& event : events)
            {
                ++eventsPerTimePoint[event.timeIndex];
            }
            emit burstStarted(burst, eventsPerTimePoint);
            if (!runBurst(events, hook, state, &end, &errorMessage))
            {
                break;
            }
        }
        restoreInitialState(state);
        m_running.store(false);
        if (errorMessage.isEmpty())
        {
            emit (this->*end)();
        }
        else
        {
            emit sequenceError(errorMessage);
        }
    }

    // Executes the events of one burst in order
    bool MDAManager::runBurst(const QList<AcquisitionEvent>& events, const MDAHook& hook, SequenceState& state,
                              EndSignal* end, QString* sequenceErrorMessage)
    {
        // With hooks every event is taken on its own, without hardware sequences, so that each one
        // passes both hook points
        const bool hooked = static_cast<bool>(hook);
        const std::function<bool()> isCanceled = [this]() { return canceled(); };
        const auto endWith = [end](EndSignal signal)
        {
            *end = signal;
            return false;
        };
        const auto fail = [sequenceErrorMessage](const QString& message)
        {
            *sequenceErrorMessage = message;
            return false;
        };
        // What a skipped event would have done for the events after it: run the autofocus of its
        // position
        bool carryAutofocus = false;
        int carryPosition = -1;

        for (int index = 0; index < events.size();)
        {
            AcquisitionEvent event = events.at(index);
            if (!waitForEvent(event, state, sequenceErrorMessage))
            {
                return endWith(&MDAManager::sequenceCanceled);
            }

            if (hooked)
            {
                // With hooks the shutter closes after every event, so it is closed while a client answers
                event.closeShutterAfter = true;
                event.autofocusBefore = event.autofocusBefore
                    || (carryAutofocus && event.positionIndex == carryPosition);
                MDAOutput request;
                request.event = event;
                const HookReply reply = hook(HookPoint::BeforeEvent, request, isCanceled);
                if (canceled())
                {
                    return endWith(&MDAManager::sequenceCanceled);
                }
                if (reply.action == HookReply::Action::Stop)
                {
                    return endWith(&MDAManager::sequenceStopped);
                }
                if (reply.action == HookReply::Action::Skip)
                {
                    // A skipped event takes no frames and leaves no record, as the events a
                    // canceled run did not reach, but it counts as reached
                    carryAutofocus = event.autofocusBefore;
                    carryPosition = event.positionIndex;
                    emit eventSkipped(request);
                    ++index;
                    continue;
                }
                carryAutofocus = false;
                QString hookError;
                if (!applyHookChanges(event, reply, state, &hookError))
                {
                    return fail(hookError);
                }
            }

            QList<MDAOutput> outputs;
            QString errorMessage;
            int consumed = 1;
            std::vector<double> focusPositions;
            std::vector<PropertySequence> properties;
            const int length = hooked ? 1 : sequenceLength(events, index, state, focusPositions, properties);
            bool handled = false;
            if (length > 1)
            {
                handled = execSequence(events, index, length, focusPositions, properties, state, outputs,
                                       &errorMessage);
                if (handled)
                {
                    consumed = length;
                }
                else if (!outputs.isEmpty() || canceled())
                {
                    // The camera had started, so the sample was lit for the images of the block. Taking
                    // them again one by one exposed it twice, so the run ends with what was taken.
                    for (const MDAOutput& output : outputs)
                    {
                        emit eventFinished(output);
                    }
                    return canceled() ? endWith(&MDAManager::sequenceCanceled) : fail(errorMessage);
                }
                else
                {
                    // Nothing was exposed yet, so the events are taken one by one
                    qWarning().noquote() << "Hardware sequence not used:" << errorMessage;
                    errorMessage.clear();
                }
            }
            if (!handled)
            {
                MDAOutput output;
                output.event = event;
                output.startedTimestampNs = timestampNs();
                const bool ready = setupEvent(event, state, &errorMessage);
                if (needsFocus(event, state))
                {
                    output.event.focusZUm = focusTarget(event, state);
                }
                // A cancel during the stage move of the event still opened the shutter and exposed
                if (canceled())
                {
                    return endWith(&MDAManager::sequenceCanceled);
                }
                output.succeeded = ready
                    && openShutter(state, &errorMessage)
                    && m_hardwareRuntime->snap(event.cameraIds, output.frames, output.exposuresMs, &errorMessage);
                if (event.closeShutterAfter)
                {
                    output.succeeded = closeShutter(state, output.succeeded ? &errorMessage : nullptr)
                        && output.succeeded;
                }
                output.completedTimestampNs = timestampNs();
                output.errorMessage = output.succeeded
                                          ? QString()
                                          : (errorMessage.isEmpty()
                                                 ? QStringLiteral("Failed to execute acquisition event")
                                                 : errorMessage);
                outputs.push_back(std::move(output));
            }

            for (const MDAOutput& output : outputs)
            {
                for (auto frame = output.frames.cbegin(); frame != output.frames.cend(); ++frame)
                {
                    state.lightExposureS += output.exposuresMs.value(frame.key()) / 1000.0;
                }
                emit eventFinished(output);
                if (!output.succeeded)
                {
                    return canceled() ? endWith(&MDAManager::sequenceCanceled) : fail(output.errorMessage);
                }
            }
            if (hooked)
            {
                const HookReply reply = hook(HookPoint::AfterEvent, outputs.constFirst(), isCanceled);
                if (canceled())
                {
                    return endWith(&MDAManager::sequenceCanceled);
                }
                if (reply.action == HookReply::Action::Stop)
                {
                    return endWith(&MDAManager::sequenceStopped);
                }
            }
            index += consumed;
        }
        return true;
    }

    // Takes the changes of a hook reply into the event. A position the event did not have starts
    // from where the stage is. The z of a reply is where the focus goes, so the autofocus shift of
    // the position, which the focus of an event adds to its Z, is taken off it here.
    bool MDAManager::applyHookChanges(AcquisitionEvent& event,
                                      const HookReply& reply,
                                      const SequenceState& state,
                                      QString* errorMessage) const
    {
        if ((reply.x || reply.y) && !event.hasXY)
        {
            if (!m_hardwareRuntime->getXYPosition(m_hardwareRuntime->defaultXYStage(), event.x, event.y))
            {
                if (errorMessage)
                {
                    *errorMessage = QStringLiteral("Failed to read the stage position for the hook reply");
                }
                return false;
            }
            event.hasXY = true;
        }
        event.x = reply.x.value_or(event.x);
        event.y = reply.y.value_or(event.y);
        if (reply.z)
        {
            event.z = *reply.z - state.focusShift.value(event.positionIndex, 0.0);
            event.hasZ = true;
        }
        event.exposureMs = reply.exposureMs.value_or(event.exposureMs);
        event.changedByHook = reply.x || reply.y || reply.z || reply.exposureMs;
        return true;
    }

    // Remembers what the hardware is set to before the sequence, so it can be put back, and
    // checks what the events need before anything moves
    bool MDAManager::captureInitialState(const QList<AcquisitionEvent>& events, bool hooked,
                                         SequenceState& state, QString* errorMessage)
    {
        // A hook reply can move the stages of any event
        bool usesXY = hooked;
        bool usesZ = hooked;
        bool autofocus = false;
        QStringList cameras;
        QHash<QString, QStringList> presets;
        // An event without Z among events with Z is taken at the focus at the start also with no
        // offset. Testing only for an offset left it at the Z of the position before.
        const bool anyZ = std::any_of(events.begin(), events.end(),
                                      [](const AcquisitionEvent& event) { return event.hasZ; });
        for (const AcquisitionEvent& event : events)
        {
            usesXY = usesXY || event.hasXY;
            usesZ = usesZ || event.hasZ || event.zOffsetUm != 0.0 || event.autofocusBefore;
            state.usesOffsets = state.usesOffsets
                || (!event.hasZ && (anyZ || event.zOffsetUm != 0.0 || event.autofocusBefore));
            autofocus = autofocus || event.autofocusBefore;
            for (const QString& camera : event.cameraIds)
            {
                if (!cameras.contains(camera)) cameras.append(camera);
            }
            if (!event.channelPreset.isEmpty() && !presets[event.channelGroup].contains(event.channelPreset))
            {
                presets[event.channelGroup].append(event.channelPreset);
            }
        }
        if (autofocus && !m_hardwareRuntime->hasAutofocus())
        {
            if (errorMessage) *errorMessage = QStringLiteral("No autofocus device is available");
            return false;
        }
        if (usesXY)
        {
            const QString stage = m_hardwareRuntime->defaultXYStage();
            state.hasInitialXY = !stage.isEmpty()
                && m_hardwareRuntime->getXYPosition(stage, state.initialX, state.initialY);
        }
        const QString focus = m_hardwareRuntime->defaultZStage();
        if (usesZ)
        {
            state.hasInitialZ = !focus.isEmpty() && m_hardwareRuntime->getZPosition(focus, state.initialZ);
            state.zKnown = state.hasInitialZ;
            state.z = state.initialZ;
        }
        if (state.usesOffsets && !state.hasInitialZ)
        {
            if (errorMessage) *errorMessage = QStringLiteral("Focus position is not available");
            return false;
        }
        // The offsets move from the focus at the start, which is read here, so they are checked
        // against the limits here, before any event moves
        if (state.usesOffsets)
        {
            for (const AcquisitionEvent& event : events)
            {
                if (!event.hasZ
                    && !m_hardwareRuntime->checkLimit(focus, QStringLiteral("Z"), state.initialZ + event.zOffsetUm,
                                                      errorMessage))
                {
                    return false;
                }
            }
        }
        for (const QString& camera : cameras)
        {
            double exposureMs = 0.0;
            if (m_hardwareRuntime->getExposure(camera, exposureMs))
            {
                state.initialExposures.insert(camera, exposureMs);
            }
        }
        // The properties of the presets are read before any is applied. The preset of the group puts
        // back the roles.
        for (auto it = presets.cbegin(); it != presets.cend(); ++it)
        {
            state.initialPresets.insert(it.key(), m_hardwareRuntime->currentConfig(it.key()));
            for (const QString& preset : it.value())
            {
                for (const ConfigSetting& setting : m_hardwareRuntime->configProperties(it.key(), preset))
                {
                    const bool known = std::any_of(state.initialProperties.begin(), state.initialProperties.end(),
                        [&setting](const ConfigSetting& entry)
                        {
                            return entry.device == setting.device && entry.property == setting.property;
                        });
                    if (!known)
                    {
                        state.initialProperties.push_back(
                            {setting.device, setting.property,
                             m_hardwareRuntime->getProperty(setting.device, setting.property, true)});
                    }
                }
            }
        }
        if (autofocus)
        {
            state.continuousFocusEnabled = m_hardwareRuntime->isContinuousFocusEnabled();
            state.continuousFocusLocked = m_hardwareRuntime->isContinuousFocusLocked();
        }
        // As Micro-Manager, the sequence opens and closes the shutter itself around the images
        // when the core did, with the automatic shutter off, so that one exposure of several
        // cameras opens it once and a block of events keeps it open
        state.initialAutoShutter = m_hardwareRuntime->autoShutter();
        state.holdShutter = state.initialAutoShutter && !m_hardwareRuntime->defaultShutter().isEmpty();
        if (state.holdShutter)
        {
            m_hardwareRuntime->setAutoShutter(false);
        }
        return true;
    }

    const std::vector<ConfigSetting>& MDAManager::presetSettings(SequenceState& state,
                                                                 const QString& group,
                                                                 const QString& preset) const
    {
        const QString key = group + QLatin1Char('\n') + preset;
        auto it = state.presetSettings.find(key);
        if (it == state.presetSettings.end())
        {
            it = state.presetSettings.insert(key, m_hardwareRuntime->configSettings(group, preset));
        }
        return it.value();
    }

    bool MDAManager::needsFocus(const AcquisitionEvent& event, const SequenceState& state) const
    {
        return event.hasZ || state.usesOffsets;
    }

    // The Z of an event, or the focus at the start with the offset of an event without Z, both
    // shifted by what the autofocus found at the position
    double MDAManager::focusTarget(const AcquisitionEvent& event, const SequenceState& state) const
    {
        const double shift = state.focusShift.value(event.positionIndex, 0.0);
        return event.hasZ ? event.z + shift : state.initialZ + shift + event.zOffsetUm;
    }

    double MDAManager::focusReference(const AcquisitionEvent& event, const SequenceState& state) const
    {
        return event.hasZ ? focusTarget(event, state) - event.zSliceUm : focusTarget(event, state) - event.zOffsetUm;
    }

    // Opens the shutter for an event, unless the event before kept it open
    bool MDAManager::openShutter(SequenceState& state, QString* errorMessage)
    {
        // Opened whenever it is closed, not only at the start of a block: a hardware sequence that
        // was split closes it at its end, and the rest of the block was taken dark
        if (!state.holdShutter || state.shutterOpen)
        {
            return true;
        }
        QString error;
        if (!m_hardwareRuntime->setDefaultShutterOpen(true, &error))
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("Failed to open the shutter: %1").arg(error);
            }
            return false;
        }
        state.shutterOpen = true;
        return true;
    }

    // A shutter that does not close leaves the sample lit, so the sequence ends
    bool MDAManager::closeShutter(SequenceState& state, QString* errorMessage)
    {
        if (!state.holdShutter || !state.shutterOpen)
        {
            return true;
        }
        QString error;
        if (!m_hardwareRuntime->setDefaultShutterOpen(false, &error))
        {
            if (errorMessage) *errorMessage = QStringLiteral("Failed to close the shutter: %1").arg(error);
            return false;
        }
        state.shutterOpen = false;
        return true;
    }

    // Puts the hardware back as it was before the sequence: the shutter, the channel properties,
    // the exposures, the stages and the continuous focus
    void MDAManager::restoreInitialState(SequenceState& state)
    {
        QString error;
        if (state.holdShutter)
        {
            if (state.shutterOpen && !m_hardwareRuntime->setDefaultShutterOpen(false, &error))
            {
                qWarning().noquote() << "Failed to close the shutter:" << error;
            }
            m_hardwareRuntime->setAutoShutter(state.initialAutoShutter);
        }
        // A halted sequence moved the stages back and applied the first channel preset again after the
        // halt, which could switch a laser on that the halt had switched off
        if (m_hardwareRuntime->runHalted())
        {
            m_hardwareRuntime->setShutterHeldByAcquisition(false);
            return;
        }
        for (auto it = state.initialPresets.cbegin(); it != state.initialPresets.cend(); ++it)
        {
            if (!it.value().isEmpty() && m_hardwareRuntime->currentConfig(it.key()) != it.value()
                && !m_hardwareRuntime->setConfig(it.key(), it.value(), &error))
            {
                qWarning().noquote() << "Failed to restore the channel:" << error;
            }
        }
        // A channel group that was in no preset at the start had no preset to go back to, and
        // the properties a preset left half set stayed as they were
        for (const ConfigSetting& setting : state.initialProperties)
        {
            if (m_hardwareRuntime->getProperty(setting.device, setting.property, true) != setting.value
                && !m_hardwareRuntime->setProperty(setting.device, setting.property, setting.value, &error))
            {
                qWarning().noquote() << "Failed to restore" << setting.device << setting.property << ":" << error;
            }
        }
        // The exposure was left at that of the last channel
        for (auto it = state.initialExposures.cbegin(); it != state.initialExposures.cend(); ++it)
        {
            double exposureMs = 0.0;
            if (m_hardwareRuntime->getExposure(it.key(), exposureMs) && exposureMs != it.value()
                && !m_hardwareRuntime->setExposure(it.key(), it.value(), &error))
            {
                qWarning().noquote() << "Failed to restore the exposure:" << error;
            }
        }
        restoreStages(state);
        if (state.continuousFocusEnabled && !m_hardwareRuntime->isContinuousFocusEnabled()
            && !m_hardwareRuntime->enableContinuousFocus(true, &error))
        {
            qWarning().noquote() << "Failed to enable the continuous focus again:" << error;
        }
        m_hardwareRuntime->setShutterHeldByAcquisition(false);
    }

    // As pymmcore-plus, the stages that moved go back in the order that keeps the objective off the
    // sample: the focus first when it moves away from the sample, the XY stage first otherwise.
    // Without the FocusDirection of the focus device in the cfg neither order is known to be safe, so
    // two stages stay where they are. XY then Z could drag the sample along the objective. One stage
    // has no order; it was left as well, and repeated relative Z stacks walked away. So did those at
    // one XY position, where the stack began after the XY move: Z goes back there and XY stays.
    void MDAManager::restoreStages(const SequenceState& state)
    {
        bool xyBack = state.hasInitialXY && state.xyMoved;
        const bool zBack = state.hasInitialZ && state.zMoved;
        const QString focus = m_hardwareRuntime->defaultZStage();
        const int direction = focus.isEmpty() ? 0 : m_hardwareRuntime->focusDirection(focus);
        if (xyBack && zBack && direction == 0 && !state.severalXY && !state.givenZ)
        {
            xyBack = false;
        }
        if (xyBack && zBack && direction == 0)
        {
            qWarning().noquote() << QStringLiteral(
                "The stages are left where the acquisition ended, as the cfg gives no FocusDirection for %1")
                                        .arg(focus.isEmpty() ? QStringLiteral("the focus device") : focus);
            return;
        }
        QString error;
        double currentZ = state.initialZ;
        const bool moveZFirst = zBack && m_hardwareRuntime->getZPosition(focus, currentZ)
            && ((currentZ > state.initialZ && direction > 0) || (currentZ < state.initialZ && direction < 0));
        const auto restoreZ = [&]()
        {
            if (zBack && !m_hardwareRuntime->setZPosition(focus, state.initialZ, &error))
            {
                qWarning().noquote() << "Failed to restore the Z position:" << error;
            }
        };
        if (moveZFirst)
        {
            restoreZ();
        }
        const QString stage = m_hardwareRuntime->defaultXYStage();
        if (xyBack
            && !m_hardwareRuntime->setXYPosition(stage, state.initialX, state.initialY, &error))
        {
            qWarning().noquote() << "Failed to restore the XY position:" << error;
        }
        if (!moveZFirst)
        {
            restoreZ();
        }
    }

    // Moves hardware into place before capture. Settings that did not change since the
    // previous event are not sent again.
    bool MDAManager::setupEvent(const AcquisitionEvent& event,
                                SequenceState& state,
                                QString* errorMessage)
    {
        state.channelChanged = false;
        // As Micro-Manager and pymmcore-plus, the channel goes first and the exposure after it, as a
        // preset may set the exposure too
        if (!applyChannel(event, state, errorMessage))
        {
            return false;
        }
        const bool exposureChanged = !state.exposureKnown || state.channelChanged
            || state.exposureMs != event.exposureMs
            || state.exposureCameras != event.cameraIds;
        if (event.exposureMs > 0.0 && exposureChanged)
        {
            if (!setExposure(event.cameraIds, event.exposureMs, errorMessage))
            {
                return false;
            }
            state.exposureKnown = true;
            state.exposureMs = event.exposureMs;
            state.exposureCameras = event.cameraIds;
        }
        if (event.hasXY && (!state.xyKnown || state.x != event.x || state.y != event.y))
        {
            state.severalXY = state.severalXY || (state.xyMoved && (state.x != event.x || state.y != event.y));
            state.xyMoved = true;
            if (!moveXY(event.x, event.y, errorMessage))
            {
                return false;
            }
            state.xyKnown = true;
            state.x = event.x;
            state.y = event.y;
        }
        if (event.autofocusBefore)
        {
            runAutofocus(event, state);
        }
        if (needsFocus(event, state))
        {
            state.givenZ = state.givenZ || event.hasZ;
            const double target = focusTarget(event, state);
            if (!state.zKnown || state.z != target)
            {
                state.zMoved = true;
                if (!moveZ(target, errorMessage))
                {
                    return false;
                }
                state.zKnown = true;
                state.z = target;
            }
        }
        return true;
    }

    // Applies the configuration preset of the channel when it differs from the previous event
    bool MDAManager::applyChannel(const AcquisitionEvent& event,
                                  SequenceState& state,
                                  QString* errorMessage)
    {
        if (event.channelPreset.isEmpty()
            || (event.channelGroup == state.channelGroup && event.channelPreset == state.channelPreset))
        {
            return true;
        }
        QString error;
        if (!m_hardwareRuntime->setConfig(event.channelGroup, event.channelPreset, &error))
        {
            if (errorMessage)
            {
                *errorMessage = QStringLiteral("Failed to apply channel %1 of group %2: %3")
                                    .arg(event.channelPreset, event.channelGroup, error);
            }
            return false;
        }
        state.channelGroup = event.channelGroup;
        state.channelPreset = event.channelPreset;
        state.channelChanged = true;
        return true;
    }

    // Focuses with the autofocus device at the focus position the Z of the event is measured from,
    // as Micro-Manager recalls its reference Z and useq-schema takes the slice off before it
    // focuses. Focusing at the first slice of a stack moved the whole stack by that slice. The
    // distance it moved the focus shifts every later Z of the position. The continuous focus is off
    // while it runs and locks again afterwards, as in pymmcore-plus. When it fails the event goes on
    // from where the focus was, as in Micro-Manager and pymmcore-plus, which only warn.
    void MDAManager::runAutofocus(const AcquisitionEvent& event, SequenceState& state)
    {
        state.zMoved = true;
        const QString focus = m_hardwareRuntime->defaultZStage();
        const bool tracked = needsFocus(event, state) && state.hasInitialZ;
        const double reference = tracked ? focusReference(event, state) : 0.0;
        QString error;
        if (tracked && (!state.zKnown || state.z != reference))
        {
            if (!moveZ(reference, &error))
            {
                qWarning().noquote() << "Autofocus skipped:" << error;
                state.zKnown = false;
                return;
            }
            state.zKnown = true;
            state.z = reference;
        }
        if (state.continuousFocusEnabled)
        {
            m_hardwareRuntime->enableContinuousFocus(false, &error);
        }
        bool focused = false;
        for (int attempt = 0; attempt < kAutofocusTries && !focused; ++attempt)
        {
            focused = m_hardwareRuntime->runAutofocus(&error);
        }
        double after = reference;
        if (!focused || !m_hardwareRuntime->getZPosition(focus, after, &error))
        {
            qWarning().noquote() << "Autofocus failed:" << error;
            // The focus goes back to where it was before the autofocus moved it
            state.zKnown = false;
            return;
        }
        if (tracked)
        {
            state.focusShift[event.positionIndex] += after - reference;
        }
        state.zKnown = true;
        state.z = after;
        if (state.continuousFocusLocked && !m_hardwareRuntime->enableContinuousFocus(true, &error))
        {
            qWarning().noquote() << "Failed to lock the continuous focus again:" << error;
        }
    }

    // As the burst events of Micro-Manager, events run in one camera sequence while the hardware
    // steps through what changes between them: they share the camera, the exposure and the
    // position, start at the same time, have no autofocus between them, and every focus position
    // and property that changes can be sequenced for the whole block. A block stops at the longest
    // run that fits the shortest sequence of its devices, so a long run is split instead of being
    // taken one by one.
    int MDAManager::sequenceLength(const QList<AcquisitionEvent>& events,
                                   int first,
                                   SequenceState& state,
                                   std::vector<double>& focusPositions,
                                   std::vector<PropertySequence>& properties)
    {
        focusPositions.clear();
        properties.clear();
        const AcquisitionEvent& head = events.at(first);
        if (!head.hardwareSequencing || head.autofocusBefore || head.cameraIds.size() != 1
            || !m_hardwareRuntime->supportsSequence(head.cameraIds.first()))
        {
            return 1;
        }
        const QString focus = m_hardwareRuntime->defaultZStage();
        const long focusCapacity = focus.isEmpty() ? 0 : m_hardwareRuntime->focusSequenceCapacity(focus);
        const bool headFocus = needsFocus(head, state);
        const std::vector<ConfigSetting> noSettings;
        const std::vector<ConfigSetting>& headSettings = head.channelPreset.isEmpty()
            ? noSettings
            : presetSettings(state, head.channelGroup, head.channelPreset);

        std::vector<double> positions{headFocus ? focusTarget(head, state) : 0.0};
        // The value of every preset property on each event of the block
        std::vector<PropertySequence> values;
        for (const ConfigSetting& setting : headSettings)
        {
            values.push_back({setting.device, setting.property, {setting.value}});
        }
        QHash<QString, long> capacities;
        const auto capacityOf = [&](const PropertySequence& sequence)
        {
            const QString key = sequence.device + QLatin1Char('\n') + sequence.property;
            if (!capacities.contains(key))
            {
                capacities.insert(key, m_hardwareRuntime->propertySequenceCapacity(sequence.device, sequence.property));
            }
            return capacities.value(key);
        };

        // The images of a block count toward the light budget only once the block has ended, so a
        // block longer than what is left of the budget went past it, as did the block after it, which
        // began before Core had counted the first one
        int longest = static_cast<int>(events.size()) - first;
        double exposureMs = head.exposureMs;
        const std::optional<double> budget = m_hardwareRuntime->lightBudgetS();
        // A preset may set the exposure, which is known only once it is applied, so the first image
        // of a channel is taken alone. The block was cut by the exposure before the preset.
        if (budget && exposureMs <= 0.0 && !head.channelPreset.isEmpty()
            && (state.channelGroup != head.channelGroup || state.channelPreset != head.channelPreset))
        {
            return 1;
        }
        if (budget && (exposureMs > 0.0 || m_hardwareRuntime->getExposure(head.cameraIds.first(), exposureMs)))
        {
            const double usedS = std::max(state.lightExposureS, m_hardwareRuntime->lightExposureS());
            const double images = std::ceil((*budget - usedS) * 1000.0 / exposureMs);
            longest = static_cast<int>(std::clamp(images, 1.0, static_cast<double>(longest)));
        }

        int length = 1;
        while (length < longest)
        {
            const AcquisitionEvent& next = events.at(first + length);
            if (next.autofocusBefore || next.resetClock || next.cameraIds != head.cameraIds
                || next.exposureMs != head.exposureMs || next.minimumStartTimeMs != head.minimumStartTimeMs
                || next.positionIndex != head.positionIndex || next.hasXY != head.hasXY
                || next.x != head.x || next.y != head.y || next.channelGroup != head.channelGroup
                || next.channelPreset.isEmpty() != head.channelPreset.isEmpty()
                || needsFocus(next, state) != headFocus)
            {
                break;
            }
            // The presets of the block set the same properties, whose values may differ
            const std::vector<ConfigSetting>& nextSettings = next.channelPreset.isEmpty()
                ? noSettings
                : presetSettings(state, next.channelGroup, next.channelPreset);
            if (nextSettings.size() != values.size())
            {
                break;
            }
            bool matches = true;
            for (PropertySequence& sequence : values)
            {
                const auto found = std::find_if(nextSettings.begin(), nextSettings.end(),
                    [&sequence](const ConfigSetting& setting)
                    {
                        return setting.device == sequence.device && setting.property == sequence.property;
                    });
                if (found == nextSettings.end())
                {
                    matches = false;
                    break;
                }
                sequence.values.push_back(found->value);
            }
            positions.push_back(headFocus ? focusTarget(next, state) : 0.0);
            const int count = length + 1;
            const bool focusVaries = std::any_of(positions.begin(), positions.end(),
                                                 [&positions](double z) { return z != positions.front(); });
            bool fits = matches && (!focusVaries || focusCapacity >= count);
            for (const PropertySequence& sequence : values)
            {
                if (!fits) break;
                const bool varies = std::any_of(sequence.values.begin(), sequence.values.end(),
                    [&sequence](const QString& value) { return value != sequence.values.front(); });
                // A property the hardware cannot step by triggers, such as a role, has no capacity
                fits = !varies || capacityOf(sequence) >= count;
            }
            if (!fits)
            {
                positions.pop_back();
                for (PropertySequence& sequence : values)
                {
                    if (static_cast<int>(sequence.values.size()) > length) sequence.values.pop_back();
                }
                break;
            }
            ++length;
        }
        if (length < 2)
        {
            return 1;
        }
        if (std::any_of(positions.begin(), positions.end(), [&positions](double z) { return z != positions.front(); }))
        {
            focusPositions = std::move(positions);
        }
        for (PropertySequence& sequence : values)
        {
            if (std::any_of(sequence.values.begin(), sequence.values.end(),
                            [&sequence](const QString& value) { return value != sequence.values.front(); }))
            {
                properties.push_back(std::move(sequence));
            }
        }
        return length;
    }

    // Takes the events of a block in one camera sequence. The first event is set up as usual, the
    // focus and the properties that change are loaded and started, and only then is the shutter
    // opened and the camera started, as pymmcore-plus arms the devices before the camera. Arming
    // with the shutter open lit the sample before the first image. Outputs are given back for the
    // images taken also when the sequence fails, as the sample was lit for them.
    bool MDAManager::execSequence(const QList<AcquisitionEvent>& events,
                                  int first,
                                  int count,
                                  const std::vector<double>& focusPositions,
                                  const std::vector<PropertySequence>& properties,
                                  SequenceState& state,
                                  QList<MDAOutput>& outputs,
                                  QString* errorMessage)
    {
        const AcquisitionEvent& head = events.at(first);
        const QString cameraId = head.cameraIds.first();
        const QString focus = m_hardwareRuntime->defaultZStage();
        if (!setupEvent(head, state, errorMessage) || canceled())
        {
            return false;
        }

        QString error;
        bool focusArmed = false;
        bool propertiesArmed = false;
        const auto disarm = [&]()
        {
            if (focusArmed) m_hardwareRuntime->stopFocusSequence(focus);
            if (propertiesArmed) m_hardwareRuntime->stopPropertySequences(properties);
        };
        if (!focusPositions.empty())
        {
            state.zMoved = true;
            focusArmed = m_hardwareRuntime->startFocusSequence(focus, focusPositions, &error);
        }
        if ((focusPositions.empty() || focusArmed) && !properties.empty())
        {
            propertiesArmed = m_hardwareRuntime->startPropertySequences(properties, &error);
        }
        if ((!focusPositions.empty() && !focusArmed) || (!properties.empty() && !propertiesArmed))
        {
            disarm();
            if (errorMessage) *errorMessage = QStringLiteral("Failed to start the hardware sequence: %1").arg(error);
            return false;
        }
        // A stop while the devices were loaded did not keep the camera from exposing the whole block
        if (canceled())
        {
            disarm();
            return false;
        }
        if (!openShutter(state, errorMessage))
        {
            disarm();
            // Not taken again event by event, as the shutter may be partly open
            MDAOutput output;
            output.event = head;
            output.startedTimestampNs = timestampNs();
            output.completedTimestampNs = output.startedTimestampNs;
            output.errorMessage = errorMessage ? *errorMessage : QString();
            outputs.push_back(std::move(output));
            return false;
        }

        std::vector<ImageFrame> frames;
        QHash<QString, double> exposuresMs;
        const quint64 startedNs = timestampNs();
        const bool captured = m_hardwareRuntime->snapSequence(cameraId, count, frames, exposuresMs,
                                                                [this]() { return m_cancelRequested.load(); })
            && static_cast<int>(frames.size()) == count
            && std::all_of(frames.begin(), frames.end(), [](const ImageFrame& frame) { return frame.isValid(); });
        disarm();
        const bool closed = closeShutter(state, errorMessage);
        // The focus device ends on the last position it reached, and the properties on the last
        // channel or wrapped around, so the next event sets both again
        state.zKnown = focusPositions.empty() && state.zKnown;
        if (!properties.empty())
        {
            state.channelGroup.clear();
            state.channelPreset.clear();
        }
        if (!state.reportedSequence && captured)
        {
            state.reportedSequence = true;
            qInfo().noquote() << QStringLiteral("Taking %1 images in hardware sequences").arg(count);
        }

        quint64 previousNs = startedNs;
        for (int index = 0; index < count; ++index)
        {
            MDAOutput output;
            output.event = events.at(first + index);
            output.exposuresMs = exposuresMs;
            if (needsFocus(output.event, state))
            {
                output.event.focusZUm = focusTarget(output.event, state);
            }
            output.startedTimestampNs = previousNs;
            if (index < static_cast<int>(frames.size()) && frames[static_cast<std::size_t>(index)].isValid())
            {
                ImageFrame& frame = frames[static_cast<std::size_t>(index)];
                frame.cameraId = cameraId;
                output.completedTimestampNs = frame.timestampNs != 0 ? frame.timestampNs : timestampNs();
                output.succeeded = true;
                output.frames.insert(cameraId, std::move(frame));
            }
            else if (canceled())
            {
                // The images after a cancel are not missing, they were never taken
                break;
            }
            else
            {
                output.completedTimestampNs = timestampNs();
                output.errorMessage = QStringLiteral("Image %1 of the hardware sequence of %2 is missing")
                                          .arg(index + 1)
                                          .arg(cameraId);
            }
            previousNs = output.completedTimestampNs;
            // The first missing image ends the outputs. An invalid image inside a full sequence was
            // dropped without a record, and its time point never finished.
            const bool missing = !output.succeeded;
            outputs.push_back(std::move(output));
            if (missing)
            {
                break;
            }
        }
        if (!captured || !closed)
        {
            if (errorMessage && errorMessage->isEmpty())
            {
                *errorMessage = QStringLiteral("Failed to capture the image sequence");
            }
            return false;
        }
        return true;
    }

    // Applies exposure for the next event
    bool MDAManager::setExposure(const QStringList& cameraIds,
                                 double exposureMs,
                                 QString* errorMessage)
    {
        for (const QString& cameraId : cameraIds)
        {
            QString error;
            if (!m_hardwareRuntime->setExposure(cameraId, exposureMs, &error))
            {
                if (errorMessage)
                {
                    *errorMessage = error.isEmpty()
                        ? QStringLiteral("Failed to set exposure for camera: %1").arg(cameraId)
                        : error;
                }
                return false;
            }
        }
        return true;
    }

    // Moves the active XY stage to an event position
    bool MDAManager::moveXY(double x, double y, QString* errorMessage)
    {
        const QString stage = m_hardwareRuntime->defaultXYStage();
        if (stage.isEmpty())
        {
            if (errorMessage) *errorMessage = QStringLiteral("No XY stage device configured");
            return false;
        }
        return m_hardwareRuntime->setXYPosition(stage, x, y, errorMessage);
    }

    // Moves the active focus device to an event position
    bool MDAManager::moveZ(double z, QString* errorMessage)
    {
        const QString focus = m_hardwareRuntime->defaultZStage();
        if (focus.isEmpty())
        {
            if (errorMessage) *errorMessage = QStringLiteral("No focus device configured");
            return false;
        }
        return m_hardwareRuntime->setZPosition(focus, z, errorMessage);
    }
} // namespace scopeone::core::internal
