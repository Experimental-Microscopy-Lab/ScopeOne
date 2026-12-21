#include "internal/MDAManager.h"
#include "scopeone/Clock.h"

#include "internal/HardwareRuntime.h"
#include "scopeone/ConfigSetting.h"

#include <QDebug>
#include <QThread>
#include <algorithm>
#include <cmath>
#include <functional>
#include <future>
#include <utility>
#include <vector>

namespace scopeone::core::internal
{
    namespace
    {
        // Tries of the autofocus before an event goes on without it, as max_retries of useq-schema
        constexpr int kAutofocusTries = 3;

        // The wait for each image of a camera sequence, as pymmcore-plus bounds it
        int frameTimeoutMs(double exposureMs)
        {
            return static_cast<int>((std::max)(5000.0, exposureMs * 5.0));
        }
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

    // Starts one immutable acquisition event sequence
    bool MDAManager::start(const QList<AcquisitionEvent>& events, MDAHook hook, const QString& run,
                           Clock::time_point origin, bool moreBursts)
    {
        if (m_running.exchange(true))
        {
            emit sequenceError(QStringLiteral("MDA already running"));
            return false;
        }

        m_cancelRequested.store(false);
        m_halted.store(false);
        m_origin = origin;
        m_moreBursts = moreBursts;
        m_threadPool.start([this, events, hook = std::move(hook), run]()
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
            runSequence(events, hook);
        });
        return true;
    }

    // Requests cancellation for the active MDA run
    void MDAManager::requestCancel()
    {
        m_cancelRequested.store(true);
    }

    void MDAManager::requestHalt()
    {
        m_halted.store(true);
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

    void MDAManager::restoreKeptState()
    {
        if (m_stateKept && !m_running.load())
        {
            restoreInitialState(m_state);
            m_stateKept = false;
        }
    }

    MDAManager::Clock::duration MDAManager::takePausedTime()
    {
        return std::exchange(m_pausedTime, Clock::duration{});
    }

    bool MDAManager::waitForEvent(const AcquisitionEvent& event)
    {
        // The time series of each position starts its clock at its first event
        if (event.resetClock)
        {
            m_origin = Clock::now() - std::chrono::milliseconds(event.minimumStartTimeMs);
        }
        for (;;)
        {
            if (m_cancelRequested.load())
            {
                return false;
            }
            if (m_paused.load())
            {
                const Clock::time_point pausedAt = Clock::now();
                QThread::msleep(10);
                m_origin += Clock::now() - pausedAt;
                m_pausedTime += Clock::now() - pausedAt;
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

    // Executes a precomputed event sequence in order
    void MDAManager::runSequence(QList<AcquisitionEvent> events, const MDAHook& hook)
    {
        // With hooks every event is taken on its own, without hardware sequences, so that each one
        // passes both hook points
        const bool hooked = static_cast<bool>(hook);
        const std::function<bool()> canceled = [this]() { return m_cancelRequested.load(); };
        SequenceState& state = m_state;
        const auto end = [this, &state](void (MDAManager::*signal)())
        {
            m_stateKept = signal == &MDAManager::sequenceFinished && m_moreBursts;
            if (!m_stateKept)
            {
                restoreInitialState(state);
            }
            m_running.store(false);
            emit (this->*signal)();
        };
        const auto fail = [this, &state](const QString& message)
        {
            restoreInitialState(state);
            m_stateKept = false;
            m_running.store(false);
            emit sequenceError(message);
        };
        if (m_stateKept)
        {
            // The stages, channel and exposure may have been changed between the bursts
            state.channelGroup.clear();
            state.channelPreset.clear();
            state.exposureKnown = false;
            state.xyKnown = false;
            state.zKnown = false;
        }
        else
        {
            state = SequenceState{};
            QString startError;
            if (!captureInitialState(events, hooked, state, &startError))
            {
                fail(startError);
                return;
            }
        }
        // With hooks the shutter closes after every event, so it is closed while a client answers,
        // and each event of a shutter block opens it again. This is whether the block goes on.
        bool shutterBlock = false;
        // What a skipped event would have done for the events after it: run the autofocus of its
        // position
        bool carryAutofocus = false;
        int carryPosition = -1;

        for (int index = 0; index < events.size();)
        {
            AcquisitionEvent event = events.at(index);
            if (!waitForEvent(event))
            {
                end(&MDAManager::sequenceCanceled);
                return;
            }

            if (hooked)
            {
                event.openShutterBefore = event.openShutterBefore || shutterBlock;
                shutterBlock = event.openShutterBefore && !event.closeShutterAfter;
                event.closeShutterAfter = true;
                event.autofocusBefore = event.autofocusBefore
                    || (carryAutofocus && event.positionIndex == carryPosition);
                MDAOutput request;
                request.event = event;
                const HookReply reply = hook(HookPoint::BeforeEvent, request, canceled);
                if (m_cancelRequested.load())
                {
                    end(&MDAManager::sequenceCanceled);
                    return;
                }
                if (reply.action == HookReply::Action::Stop)
                {
                    end(&MDAManager::sequenceStopped);
                    return;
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
                    fail(hookError);
                    return;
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
                else if (!outputs.isEmpty())
                {
                    // The camera had started, so the sample was lit for the images of the block. Taking
                    // them again one by one exposed it twice, so the run ends with what was taken.
                    for (const MDAOutput& output : outputs)
                    {
                        emit eventFinished(output);
                    }
                    fail(errorMessage);
                    return;
                }
                else if (m_cancelRequested.load())
                {
                    end(&MDAManager::sequenceCanceled);
                    return;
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
                if (m_cancelRequested.load())
                {
                    end(&MDAManager::sequenceCanceled);
                    return;
                }
                output.succeeded = ready
                    && openShutter(event, state, &errorMessage)
                    && captureCameras(event, output, &errorMessage);
                output.succeeded = closeShutter(event, state, output.succeeded ? &errorMessage : nullptr)
                    && output.succeeded;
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
                emit eventFinished(output);
                if (!output.succeeded)
                {
                    fail(output.errorMessage);
                    return;
                }
            }
            if (hooked)
            {
                const HookReply reply = hook(HookPoint::AfterEvent, outputs.constFirst(), canceled);
                if (m_cancelRequested.load())
                {
                    end(&MDAManager::sequenceCanceled);
                    return;
                }
                if (reply.action == HookReply::Action::Stop)
                {
                    end(&MDAManager::sequenceStopped);
                    return;
                }
            }
            index += consumed;
        }

        end(&MDAManager::sequenceFinished);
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
        // The properties of the presets are read before any is applied. Core settings are roles,
        // which the preset of the group puts back.
        for (auto it = presets.cbegin(); it != presets.cend(); ++it)
        {
            state.initialPresets.insert(it.key(), m_hardwareRuntime->currentConfig(it.key()));
            for (const QString& preset : it.value())
            {
                for (const ConfigSetting& setting : presetSettings(state, it.key(), preset))
                {
                    const bool known = std::any_of(state.initialProperties.begin(), state.initialProperties.end(),
                        [&setting](const ConfigSetting& entry)
                        {
                            return entry.device == setting.device && entry.property == setting.property;
                        });
                    if (!known && setting.device != QStringLiteral("Core"))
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

    // Opens the shutter at the start of a block of events and keeps it open until the block ends
    bool MDAManager::openShutter(const AcquisitionEvent& event,
                                 SequenceState& state,
                                 QString* errorMessage)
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

    // Closes the shutter after the last event of a block. A shutter that does not close leaves the
    // sample lit, so the sequence ends.
    bool MDAManager::closeShutter(const AcquisitionEvent& event, SequenceState& state, QString* errorMessage)
    {
        if (!state.holdShutter || !state.shutterOpen || !event.closeShutterAfter)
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
        if (m_halted.load())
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

    // As pymmcore-plus, the stages go back in the order that keeps the objective off the sample:
    // the focus first when it moves away from the sample, the XY stage first otherwise. Without
    // the FocusDirection of the focus device in the cfg neither order is known to be safe, so the
    // stages stay where they are. XY then Z could drag the sample along the objective.
    void MDAManager::restoreStages(const SequenceState& state)
    {
        if (!state.hasInitialXY && !state.hasInitialZ)
        {
            return;
        }
        const QString focus = m_hardwareRuntime->defaultZStage();
        const int direction = focus.isEmpty() ? 0 : m_hardwareRuntime->focusDirection(focus);
        if (direction == 0)
        {
            qWarning().noquote() << QStringLiteral(
                "The stages are left where the acquisition ended, as the cfg gives no FocusDirection for %1")
                                        .arg(focus.isEmpty() ? QStringLiteral("the focus device") : focus);
            return;
        }
        QString error;
        double currentZ = state.initialZ;
        const bool moveZFirst = state.hasInitialZ && m_hardwareRuntime->getZPosition(focus, currentZ)
            && ((currentZ > state.initialZ && direction > 0) || (currentZ < state.initialZ && direction < 0));
        const auto restoreZ = [&]()
        {
            if (state.hasInitialZ && !m_hardwareRuntime->setZPosition(focus, state.initialZ, &error))
            {
                qWarning().noquote() << "Failed to restore the Z position:" << error;
            }
        };
        if (moveZFirst)
        {
            restoreZ();
        }
        const QString stage = m_hardwareRuntime->defaultXYStage();
        if (state.hasInitialXY && !stage.isEmpty()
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
            const double target = focusTarget(event, state);
            if (!state.zKnown || state.z != target)
            {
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

        int length = 1;
        while (first + length < events.size())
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
        const AcquisitionEvent& last = events.at(first + count - 1);
        const QString cameraId = head.cameraIds.first();
        const QString focus = m_hardwareRuntime->defaultZStage();
        if (!setupEvent(head, state, errorMessage) || m_cancelRequested.load())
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
        if (m_cancelRequested.load())
        {
            disarm();
            return false;
        }
        if (!openShutter(head, state, errorMessage))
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
        const quint64 startedNs = timestampNs();
        const bool captured = m_hardwareRuntime->snapSequence(cameraId, count, frames, frameTimeoutMs(head.exposureMs))
            && static_cast<int>(frames.size()) == count
            && std::all_of(frames.begin(), frames.end(), [](const ImageFrame& frame) { return frame.isValid(); });
        disarm();
        AcquisitionEvent closing = last;
        closing.closeShutterAfter = true;
        const bool closed = closeShutter(closing, state, errorMessage);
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
            if (outputs.isEmpty())
            {
                // The camera took nothing, yet the shutter was open, so the block is not taken again
                MDAOutput output;
                output.event = head;
                output.startedTimestampNs = startedNs;
                output.completedTimestampNs = timestampNs();
                output.errorMessage = errorMessage ? *errorMessage : QString();
                outputs.push_back(std::move(output));
            }
            return false;
        }
        return true;
    }

    // Captures one event on all its cameras at once, with the shutter that the sequence opened for
    // all of them. Each camera opened and closed the shared shutter itself, so the first to finish
    // closed it while another was still exposing. The frames of the cameras that succeeded are kept
    // also when another failed.
    bool MDAManager::captureCameras(const AcquisitionEvent& event,
                                    MDAOutput& output,
                                    QString* errorMessage)
    {
        const int captureTimeoutMs = static_cast<int>((std::max)(1500.0, event.exposureMs * 4.0 + 500.0));

        struct CaptureResult
        {
            QString cameraId;
            ImageFrame frame;
            bool ok{false};
            QString error;
        };

        std::vector<std::future<CaptureResult>> futures;
        futures.reserve(static_cast<size_t>(event.cameraIds.size()));
        for (const QString& cameraId : event.cameraIds)
        {
            futures.emplace_back(std::async(std::launch::async, [this, cameraId, captureTimeoutMs]()
            {
                CaptureResult result;
                result.cameraId = cameraId;
                if (!m_hardwareRuntime->snap(cameraId, result.frame, captureTimeoutMs))
                {
                    result.error = QStringLiteral("Failed to capture frame from camera: %1").arg(cameraId);
                    return result;
                }
                if (!result.frame.isValid())
                {
                    result.error = QStringLiteral("Empty frame from camera: %1").arg(cameraId);
                    return result;
                }
                result.ok = true;
                return result;
            }));
        }

        bool ok = true;
        for (auto& future : futures)
        {
            CaptureResult result = future.get();
            if (!result.ok)
            {
                if (errorMessage && ok) *errorMessage = result.error;
                ok = false;
                continue;
            }
            result.frame.cameraId = result.cameraId;
            output.frames.insert(result.cameraId, std::move(result.frame));
        }
        return ok;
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
