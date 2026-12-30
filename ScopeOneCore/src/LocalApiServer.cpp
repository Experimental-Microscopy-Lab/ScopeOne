#include "scopeone/LocalApiServer.h"
#include "scopeone/SharedFrame.h"

#include "scopeone/ImageSceneModel.h"
#include "scopeone/ImageWorkspace.h"
#include "scopeone/Log.h"
#include "scopeone/ScopeOneCore.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QFutureWatcher>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QUuid>
#include <QtEndian>
#include <QtGlobal>
#include <QtConcurrent>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#if defined(_WIN32)
// The min and max macros of windows.h break std::min and std::max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace scopeone::core
{

    namespace
    {
        constexpr quint32 kMaxMessageBytes = 64 * 1024 * 1024;
#if defined(_WIN32)
        const QString kServerName = QStringLiteral(R"(\\.\pipe\ScopeOne.Api.local)");
#else
        // QLocalServer turns this into a unix socket at <tempdir>/ScopeOne.Api.local
        const QString kServerName = QStringLiteral("ScopeOne.Api.local");
#endif
        constexpr int kFrameMappingSize = kSharedFrameHeaderSize + kSharedFrameMaxBytes;
        // The events a socket can subscribe to
        const QStringList kEventNames{
            QStringLiteral("config_loaded"), QStringLiteral("config_unloaded"),
            QStringLiteral("preview_state"), QStringLiteral("stage_moved"),
            QStringLiteral("experiment_state"), QStringLiteral("time_point"), QStringLiteral("recording_saved"),
            QStringLiteral("skill_state"), QStringLiteral("measurement"), QStringLiteral("trigger_fired"), QStringLiteral("log"),
            QStringLiteral("halted"),
            QStringLiteral("property_changed"), QStringLiteral("exposure_changed"),
            QStringLiteral("config_group_changed"), QStringLiteral("pixel_size_changed"),
            QStringLiteral("image_snapped"),
            // Sent to the socket that set the hooks, whether or not it subscribed
            QStringLiteral("before_event"), QStringLiteral("after_event")
        };
        const QStringList kHardwareMutationOperations{
            QStringLiteral("load_config"), QStringLiteral("unload_config"),
            QStringLiteral("start_preview"), QStringLiteral("stop_preview"),
            QStringLiteral("set_config"), QStringLiteral("set_config_preset"),
            QStringLiteral("remove_config_preset"), QStringLiteral("rename_config_preset"),
            QStringLiteral("add_config_group"), QStringLiteral("remove_config_group"),
            QStringLiteral("rename_config_group"), QStringLiteral("set_config_group_properties"),
            QStringLiteral("set_light_source"), QStringLiteral("set_property"),
            QStringLiteral("set_exposure"), QStringLiteral("set_camera_pixel_size"),
            QStringLiteral("set_roi"), QStringLiteral("set_half_roi"),
            QStringLiteral("clear_roi"), QStringLiteral("move_xy_relative"),
            QStringLiteral("move_z_relative"), QStringLiteral("move_xy_to"),
            QStringLiteral("move_z_to"), QStringLiteral("start_experiment"),
            QStringLiteral("cancel_experiment"), QStringLiteral("pause_experiment"), QStringLiteral("record"),
            QStringLiteral("snap"), QStringLiteral("start_stage_mosaic"), QStringLiteral("cancel_stage_mosaic"),
            QStringLiteral("run_skill"), QStringLiteral("cancel_skill"),
            QStringLiteral("set_triggers"), QStringLiteral("set_hooks"), QStringLiteral("hook_reply"),
            QStringLiteral("halt")
        };
        // What a halt refuses until the operator resets it: the requests that start or move something.
        // It refused every request that acquires, so a client could not even save what it had taken.
        const QStringList kHaltedOperations{
            QStringLiteral("load_config"), QStringLiteral("unload_config"),
            QStringLiteral("start_preview"), QStringLiteral("set_config"), QStringLiteral("set_property"),
            QStringLiteral("move_xy_relative"), QStringLiteral("move_z_relative"),
            QStringLiteral("move_xy_to"), QStringLiteral("move_z_to"),
            QStringLiteral("start_experiment"), QStringLiteral("record"), QStringLiteral("snap"),
            QStringLiteral("start_stage_mosaic"), QStringLiteral("run_skill")
        };
        const QStringList kFilesystemMutationOperations{
            QStringLiteral("save_experiment"), QStringLiteral("start_experiment"),
            QStringLiteral("save_frame_mapping"), QStringLiteral("session_save"),
            QStringLiteral("save_image_window"), QStringLiteral("set_config_preset"),
            QStringLiteral("remove_config_preset"), QStringLiteral("rename_config_preset"),
            QStringLiteral("add_config_group"), QStringLiteral("remove_config_group"),
            QStringLiteral("rename_config_group"), QStringLiteral("set_config_group_properties"),
            QStringLiteral("set_light_source"), QStringLiteral("set_episode_directory"),
            QStringLiteral("set_camera_pixel_size")
        };
        const QStringList kProcessingMutationOperations{
            QStringLiteral("add_processing_module"), QStringLiteral("remove_processing_module"),
            QStringLiteral("set_processing_module_parameters"), QStringLiteral("reset_processing_module_state"),
            QStringLiteral("set_processing_bit_depth"), QStringLiteral("set_realtime_processing"),
            QStringLiteral("add_python_script"), QStringLiteral("remove_python_script")
        };
        // The requests that change the configuration, or what Core runs on its own: the processing,
        // which runs code, and the triggers
        const QStringList kConfigureOperations = QStringList{
            QStringLiteral("load_config"), QStringLiteral("unload_config"),
            QStringLiteral("set_config_preset"), QStringLiteral("remove_config_preset"),
            QStringLiteral("rename_config_preset"), QStringLiteral("add_config_group"),
            QStringLiteral("remove_config_group"), QStringLiteral("rename_config_group"),
            QStringLiteral("set_config_group_properties"), QStringLiteral("set_light_source"),
            QStringLiteral("set_camera_pixel_size"), QStringLiteral("set_triggers")
        } + kProcessingMutationOperations;

        // The access a request needs: Configure for the configuration and the processing, Acquire for
        // any other change of the hardware or the files, and of the sessions held, Observe for the rest
        LocalApiServer::Access requiredAccess(const QString& type)
        {
            if (kConfigureOperations.contains(type))
            {
                return LocalApiServer::Access::Configure;
            }
            if (kHardwareMutationOperations.contains(type) || kFilesystemMutationOperations.contains(type)
                || type == QStringLiteral("session_close") || type == QStringLiteral("load_experiment"))
            {
                return LocalApiServer::Access::Acquire;
            }
            return LocalApiServer::Access::Observe;
        }

        // Encodes one JSON object with a little endian size prefix
        QByteArray encodeMessage(const QJsonObject& message)
        {
            const QByteArray payload = QJsonDocument(message).toJson(QJsonDocument::Compact);
            if (payload.isEmpty() || payload.size() > kMaxMessageBytes)
            {
                return {};
            }
            QByteArray framed;
            framed.resize(static_cast<int>(sizeof(quint32)));
            qToLittleEndian<quint32>(static_cast<quint32>(payload.size()),
                                     reinterpret_cast<uchar*>(framed.data()));
            framed += payload;
            return framed;
        }

        enum class DecodeResult
        {
            Incomplete,
            Complete,
            Error
        };

        // Decodes one framed JSON message from a socket buffer
        DecodeResult tryDecodeMessage(QByteArray& buffer, QJsonObject& message)
        {
            if (buffer.size() < static_cast<int>(sizeof(quint32)))
            {
                return DecodeResult::Incomplete;
            }

            const quint32 payloadSize =
                qFromLittleEndian<quint32>(reinterpret_cast<const uchar*>(buffer.constData()));
            if (payloadSize == 0 || payloadSize > kMaxMessageBytes)
            {
                buffer.clear();
                return DecodeResult::Error;
            }

            const int frameSize = static_cast<int>(sizeof(quint32) + payloadSize);
            if (buffer.size() < frameSize)
            {
                return DecodeResult::Incomplete;
            }

            const QByteArray payload = buffer.mid(static_cast<int>(sizeof(quint32)), static_cast<int>(payloadSize));
            buffer.remove(0, frameSize);

            QJsonParseError parseError{};
            const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
            if (parseError.error != QJsonParseError::NoError || !document.isObject())
            {
                return DecodeResult::Error;
            }

            message = document.object();
            return DecodeResult::Complete;
        }

        // Creates a standard local API response object
        QJsonObject makeResponse(const QString& type, bool ok)
        {
            QJsonObject response;
            response.insert(QStringLiteral("type"), type);
            response.insert(QStringLiteral("ok"), ok);
            return response;
        }

        // The hook points that are on and their timeout
        QJsonObject hooksToJson(const scopeone::core::ScopeOneCore* core)
        {
            QStringList points;
            for (const auto point : core->hooks())
            {
                points.append(scopeone::core::ScopeOneCore::hookPointName(point));
            }
            QJsonObject hooks;
            hooks.insert(QStringLiteral("hooks"), QJsonArray::fromStringList(points));
            hooks.insert(QStringLiteral("timeoutMs"), core->hookTimeoutMs());
            return hooks;
        }

        // Creates a failed response carrying the reason
        QJsonObject errorResponse(const QString& type, const QString& message)
        {
            QJsonObject response = makeResponse(type, false);
            response.insert(QStringLiteral("error"), message);
            return response;
        }

        // Converts one image window to local API JSON
        QJsonObject imageDocumentToJson(const ImageDocumentInfo& document)
        {
            QJsonObject object;
            object.insert(QStringLiteral("documentId"), document.id);
            object.insert(QStringLiteral("title"), document.title);
            object.insert(QStringLiteral("sessionId"), document.sessionId);
            object.insert(QStringLiteral("cameraId"), document.cameraId);
            object.insert(QStringLiteral("frameIndex"), document.frameIndex);
            object.insert(QStringLiteral("frameCount"), document.frameCount);
            object.insert(QStringLiteral("ready"), document.ready);
            object.insert(QStringLiteral("active"), document.active);
            return object;
        }

        // Converts one markup to local API JSON
        QJsonObject markupToJson(const ImageSceneModel::Markup& markup)
        {
            QJsonObject object;
            object.insert(QStringLiteral("id"), markup.id);
            object.insert(QStringLiteral("type"), ImageSceneModel::typeName(markup.type));
            object.insert(QStringLiteral("role"), ImageSceneModel::roleName(markup.role));
            object.insert(QStringLiteral("layerKey"), markup.layerKey);
            object.insert(QStringLiteral("layerKind"), ImageSceneModel::layerKindName(markup.layerKind));
            object.insert(QStringLiteral("sourceId"), markup.sourceId);
            object.insert(QStringLiteral("coordinateSpace"), QStringLiteral("image"));
            object.insert(QStringLiteral("label"), markup.label);
            object.insert(QStringLiteral("visible"), markup.visible);
            object.insert(QStringLiteral("selected"), markup.selected);
            if (markup.type == ImageSceneModel::MarkupType::Line)
            {
                object.insert(QStringLiteral("x1"), markup.start.x());
                object.insert(QStringLiteral("y1"), markup.start.y());
                object.insert(QStringLiteral("x2"), markup.end.x());
                object.insert(QStringLiteral("y2"), markup.end.y());
            }
            else if (markup.type == ImageSceneModel::MarkupType::Rect)
            {
                object.insert(QStringLiteral("x"), markup.rect.x());
                object.insert(QStringLiteral("y"), markup.rect.y());
                object.insert(QStringLiteral("width"), markup.rect.width());
                object.insert(QStringLiteral("height"), markup.rect.height());
            }
            return object;
        }

        ImageSceneModel::MarkupRole markupRoleFromJson(const QJsonValue& value)
        {
            QString roleName = value.toString().trimmed().toLower();
            roleName.remove(QLatin1Char('_'));
            roleName.remove(QLatin1Char('-'));
            roleName.remove(QLatin1Char(' '));
            if (roleName == QStringLiteral("crosssection") || roleName == QStringLiteral("lineprofile"))
            {
                return ImageSceneModel::MarkupRole::CrossSection;
            }
            if (roleName == QStringLiteral("roi"))
            {
                return ImageSceneModel::MarkupRole::Roi;
            }
            if (roleName == QStringLiteral("measurement") || roleName == QStringLiteral("measure"))
            {
                return ImageSceneModel::MarkupRole::Measurement;
            }
            return ImageSceneModel::MarkupRole::Generic;
        }

        // Converts device property metadata to JSON
        QJsonObject propertyInfoToJson(const scopeone::core::ScopeOneCore::DevicePropertyInfo& info)
        {
            QJsonObject object;
            object.insert(QStringLiteral("name"), info.name());
            object.insert(QStringLiteral("value"), info.value());
            object.insert(QStringLiteral("type"), info.type());
            object.insert(QStringLiteral("readOnly"), info.isReadOnly());
            object.insert(QStringLiteral("preInit"), info.isPreInit());
            object.insert(QStringLiteral("allowedValues"), QJsonArray::fromStringList(info.allowedValues()));
            object.insert(QStringLiteral("hasLimits"), info.hasLimits());
            if (info.hasLimits())
            {
                object.insert(QStringLiteral("lowerLimit"), info.lowerLimit());
                object.insert(QStringLiteral("upperLimit"), info.upperLimit());
            }
            return object;
        }

        QString processingModuleIdFromJson(const QJsonValue& value)
        {
            return value.isString() ? value.toString().trimmed() : QString{};
        }

        QJsonObject processingModuleToJson(
            int index,
            const scopeone::core::ScopeOneCore::ProcessingModuleInfo& info)
        {
            QJsonObject object;
            object.insert(QStringLiteral("index"), index);
            object.insert(QStringLiteral("kind"), info.id());
            object.insert(QStringLiteral("name"), info.name());
            object.insert(QStringLiteral("enabled"), info.enabled());
            object.insert(QStringLiteral("parameters"), QJsonObject::fromVariantMap(info.parameters()));
            return object;
        }

        QJsonObject processingModuleDescriptorToJson(
            const scopeone::core::ProcessingModuleDescriptor& descriptor)
        {
            QJsonObject object;
            object.insert(QStringLiteral("id"), descriptor.id);
            object.insert(QStringLiteral("name"), descriptor.name);
            object.insert(QStringLiteral("provider"), descriptor.providerId);
            object.insert(QStringLiteral("schemaVersion"), descriptor.schemaVersion);
            QJsonArray parameters;
            for (const auto& parameter : descriptor.parameters)
            {
                QJsonObject item;
                item.insert(QStringLiteral("key"), parameter.key);
                item.insert(QStringLiteral("name"), parameter.name);
                item.insert(QStringLiteral("type"), static_cast<int>(parameter.type));
                item.insert(QStringLiteral("default"), QJsonValue::fromVariant(parameter.defaultValue));
                item.insert(QStringLiteral("minimum"), QJsonValue::fromVariant(parameter.minimum));
                item.insert(QStringLiteral("maximum"), QJsonValue::fromVariant(parameter.maximum));
                parameters.append(item);
            }
            object.insert(QStringLiteral("parameters"), parameters);
            return object;
        }

        QJsonArray processingModulesToJson(
            const QList<scopeone::core::ScopeOneCore::ProcessingModuleInfo>& modules)
        {
            QJsonArray array;
            for (int i = 0; i < modules.size(); ++i)
            {
                array.append(processingModuleToJson(i, modules.at(i)));
            }
            return array;
        }

        QJsonObject processingStateToJson(const scopeone::core::ScopeOneCore* core)
        {
            QJsonObject object;
            object.insert(QStringLiteral("bitDepth"), static_cast<int>(core->processingBitDepth()));
            object.insert(QStringLiteral("realTime"), core->isRealTimeProcessingEnabled());
            object.insert(QStringLiteral("modules"), processingModulesToJson(core->processingModules()));
            return object;
        }

        QString stageMosaicStateName(scopeone::core::ScopeOneCore::StageMosaicState state)
        {
            using State = scopeone::core::ScopeOneCore::StageMosaicState;
            switch (state)
            {
            case State::Idle:
                return QStringLiteral("idle");
            case State::Running:
                return QStringLiteral("running");
            case State::Completed:
                return QStringLiteral("completed");
            case State::Canceled:
                return QStringLiteral("canceled");
            case State::Failed:
                return QStringLiteral("failed");
            }
            return QStringLiteral("failed");
        }

        QJsonObject stageMosaicStatusToJson(
            const scopeone::core::ScopeOneCore::StageMosaicStatus& status)
        {
            QJsonObject object;
            object.insert(QStringLiteral("state"), stageMosaicStateName(status.state));
            object.insert(QStringLiteral("completedTiles"), status.completedTiles);
            object.insert(QStringLiteral("totalTiles"), status.totalTiles);
            object.insert(QStringLiteral("message"), status.message);
            object.insert(QStringLiteral("sessionId"), status.sessionId);
            return object;
        }

        QJsonObject skillStatusToJson(const scopeone::core::ScopeOneCore::SkillStatus& status)
        {
            QJsonObject object;
            object.insert(QStringLiteral("state"), scopeone::core::ScopeOneCore::skillStateName(status.state));
            object.insert(QStringLiteral("skill"), status.skill);
            object.insert(QStringLiteral("message"), status.message);
            object.insert(QStringLiteral("result"), status.result);
            object.insert(QStringLiteral("episode"), status.episode);
            return object;
        }

        QString recordingPhaseName(int phase)
        {
            switch (phase)
            {
            case scopeone::core::kRecordingPhaseIdle:
                return QStringLiteral("idle");
            case scopeone::core::kRecordingPhaseRecording:
                return QStringLiteral("recording");
            case scopeone::core::kRecordingPhaseRecordingBurst:
                return QStringLiteral("recording_burst");
            case scopeone::core::kRecordingPhaseRecordingMda:
                return QStringLiteral("recording_mda");
            case scopeone::core::kRecordingPhaseWaitingNextBurst:
                return QStringLiteral("waiting_next_burst");
            case scopeone::core::kRecordingPhaseStopped:
                return QStringLiteral("stopped");
            }
            return QStringLiteral("idle");
        }

        QJsonObject recordingProgressToJson(
            const scopeone::core::ScopeOneCore::RecordingProgress& progress)
        {
            QJsonObject object;
            object.insert(QStringLiteral("phase"), recordingPhaseName(progress.phase));
            object.insert(QStringLiteral("frameCurrent"), progress.frameCurrent);
            object.insert(QStringLiteral("frameTarget"), progress.frameTarget);
            object.insert(QStringLiteral("burstCurrent"), progress.burstCurrent);
            object.insert(QStringLiteral("burstTarget"), progress.burstTarget);
            object.insert(QStringLiteral("waitRemainingMs"), progress.waitRemainingMs);
            object.insert(QStringLiteral("timeIndex"), progress.timeIndex);
            object.insert(QStringLiteral("timeCount"), progress.timeCount);
            object.insert(QStringLiteral("zIndex"), progress.zIndex);
            object.insert(QStringLiteral("zCount"), progress.zCount);
            object.insert(QStringLiteral("positionIndex"), progress.positionIndex);
            object.insert(QStringLiteral("positionCount"), progress.positionCount);
            object.insert(QStringLiteral("hasXY"), progress.hasXY);
            object.insert(QStringLiteral("x"), progress.x);
            object.insert(QStringLiteral("y"), progress.y);
            object.insert(QStringLiteral("hasZ"), progress.hasZ);
            object.insert(QStringLiteral("z"), progress.z);
            return object;
        }

        QString recordingWriterPhaseName(
            scopeone::core::ScopeOneCore::RecordingWriterPhase phase)
        {
            using Phase = scopeone::core::ScopeOneCore::RecordingWriterPhase;
            switch (phase)
            {
            case Phase::Idle:
                return QStringLiteral("idle");
            case Phase::Starting:
                return QStringLiteral("starting");
            case Phase::Writing:
                return QStringLiteral("writing");
            case Phase::Stopping:
                return QStringLiteral("stopping");
            case Phase::Completed:
                return QStringLiteral("completed");
            case Phase::Failed:
                return QStringLiteral("failed");
            }
            return QStringLiteral("idle");
        }

        QJsonObject recordingWriterStatusToJson(
            const scopeone::core::ScopeOneCore::RecordingWriterStatus& status)
        {
            QJsonObject object;
            object.insert(QStringLiteral("phase"), recordingWriterPhaseName(status.phase()));
            object.insert(QStringLiteral("pendingWriteBytes"), status.pendingWriteBytes());
            object.insert(QStringLiteral("maxPendingWriteBytes"), status.maxPendingWriteBytes());
            object.insert(QStringLiteral("framesCaptured"), status.framesCaptured());
            object.insert(QStringLiteral("framesWritten"), status.framesWritten());
            object.insert(QStringLiteral("droppedFrames"), status.droppedFrames());
            object.insert(QStringLiteral("bytesWritten"), status.bytesWritten());
            object.insert(QStringLiteral("error"), status.errorMessage());
            return object;
        }

        // Converts one supported axis name into a recording axis
        bool axisFromName(const QString& name, scopeone::core::RecordingAxis& axis)
        {
            const QString normalized = name.trimmed().toLower();
            if (normalized == QStringLiteral("time"))
            {
                axis = scopeone::core::RecordingAxis::Time;
                return true;
            }
            if (normalized == QStringLiteral("z"))
            {
                axis = scopeone::core::RecordingAxis::Z;
                return true;
            }
            if (normalized == QStringLiteral("xy"))
            {
                axis = scopeone::core::RecordingAxis::XY;
                return true;
            }
            return false;
        }

        // Reads one optional numeric array without coercing invalid values
        bool doubleArrayFromJson(const QJsonValue& value,
                                 const QString& fieldName,
                                 std::vector<double>& values,
                                 QString& errorMessage)
        {
            values.clear();
            if (value.isUndefined())
            {
                return true;
            }
            if (!value.isArray())
            {
                errorMessage = QStringLiteral("%1 must be an array").arg(fieldName);
                return false;
            }

            const QJsonArray array = value.toArray();
            values.reserve(static_cast<size_t>(array.size()));
            for (qsizetype index = 0; index < array.size(); ++index)
            {
                const QJsonValue item = array.at(index);
                if (!item.isDouble() || !std::isfinite(item.toDouble()))
                {
                    errorMessage = QStringLiteral("%1[%2] must be a finite number")
                                       .arg(fieldName)
                                       .arg(index);
                    return false;
                }
                values.push_back(item.toDouble());
            }
            return true;
        }

        // Reads one optional XY array without dropping malformed positions
        bool pointArrayFromJson(const QJsonValue& value,
                                std::vector<QPointF>& points,
                                QString& errorMessage)
        {
            points.clear();
            if (value.isUndefined())
            {
                return true;
            }
            if (!value.isArray())
            {
                errorMessage = QStringLiteral("positions must be an array");
                return false;
            }

            const QJsonArray array = value.toArray();
            points.reserve(static_cast<size_t>(array.size()));
            for (qsizetype index = 0; index < array.size(); ++index)
            {
                const QJsonValue item = array.at(index);
                double x = 0.0;
                double y = 0.0;
                if (item.isArray())
                {
                    const QJsonArray point = item.toArray();
                    if (point.size() != 2 || !point.at(0).isDouble() || !point.at(1).isDouble())
                    {
                        errorMessage = QStringLiteral("positions[%1] must contain exactly two numbers")
                                           .arg(index);
                        return false;
                    }
                    x = point.at(0).toDouble();
                    y = point.at(1).toDouble();
                }
                else if (item.isObject())
                {
                    const QJsonObject point = item.toObject();
                    if (point.size() != 2
                        || !point.value(QStringLiteral("x")).isDouble()
                        || !point.value(QStringLiteral("y")).isDouble())
                    {
                        errorMessage = QStringLiteral("positions[%1] must contain numeric x and y fields")
                                           .arg(index);
                        return false;
                    }
                    x = point.value(QStringLiteral("x")).toDouble();
                    y = point.value(QStringLiteral("y")).toDouble();
                }
                else
                {
                    errorMessage = QStringLiteral("positions[%1] must be an XY array or object").arg(index);
                    return false;
                }
                if (!std::isfinite(x) || !std::isfinite(y))
                {
                    errorMessage = QStringLiteral("positions[%1] must contain finite coordinates").arg(index);
                    return false;
                }
                points.emplace_back(x, y);
            }
            return true;
        }

        // The fields of base that given leaves out, through nested objects
        QJsonObject mergedJson(QJsonObject base, const QJsonObject& given)
        {
            for (auto it = given.begin(); it != given.end(); ++it)
            {
                const QJsonValue value = it.value();
                base.insert(it.key(), value.isObject() && base.value(it.key()).isObject()
                                          ? QJsonValue(mergedJson(base.value(it.key()).toObject(), value.toObject()))
                                          : value);
            }
            return base;
        }

        // A client gives only the fields it sets, as Micro-Manager takes only the acquisition settings;
        // the rest come from a new document with a new id that records with every camera
        bool experimentDocumentFromRequest(scopeone::core::ScopeOneCore* core,
                                           const QJsonObject& request,
                                           scopeone::core::ExperimentDocument& document,
                                           QString& errorMessage)
        {
            const QJsonValue value = request.value(QStringLiteral("document"));
            if (!value.isObject())
            {
                errorMessage = QStringLiteral("document must be an object");
                return false;
            }
            scopeone::core::ExperimentDocument defaults;
            defaults.plan.experimentId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            defaults.plan.cameraIds = core->cameraIds();
            // An empty recipe here cleared the pipeline of the operator
            defaults.plan.processing = core->processingRecipe();
            QJsonObject base = scopeone::core::experimentDocumentToJson(defaults);
            // The false of the default hid that the client gave none, and positions with a Z then had
            // their slices at the bare offsets instead of around it
            QJsonObject basePlan = base.value(QStringLiteral("plan")).toObject();
            basePlan.remove(QStringLiteral("relativeZ"));
            base.insert(QStringLiteral("plan"), basePlan);
            return scopeone::core::experimentDocumentFromJson(
                mergedJson(base, value.toObject()),
                document, &errorMessage);
        }

        // calibrate_stage writes the pixel size and the transform into the cfg, which Acquire did not
        // allow set_camera_pixel_size to do, and start_experiment replaced the processing with that of its
        // document
        LocalApiServer::Access requiredAccess(scopeone::core::ScopeOneCore* core, const QJsonObject& request)
        {
            const QString type = request.value(QStringLiteral("type")).toString().trimmed();
            if (type == QStringLiteral("run_skill")
                && request.value(QStringLiteral("skill")).toString().trimmed() == QStringLiteral("calibrate_stage"))
            {
                return LocalApiServer::Access::Configure;
            }
            scopeone::core::ExperimentDocument document;
            QString error;
            if (type == QStringLiteral("start_experiment")
                && experimentDocumentFromRequest(core, request, document, error)
                && !scopeone::core::processingRecipesEqual(core->processingRecipe(), document.plan.processing))
            {
                return LocalApiServer::Access::Configure;
            }
            return requiredAccess(type);
        }

        // Reads a string field or returns the requested default value
        QString stringValueOrDefault(const QJsonObject& object, const QString& key, const QString& defaultValue)
        {
            const QString value = object.value(key).toString().trimmed();
            return value.isEmpty() ? defaultValue : value;
        }

        QStringList stringArrayFromJson(const QJsonArray& array)
        {
            QStringList values;
            values.reserve(array.size());
            for (const QJsonValue& value : array)
            {
                const QString text = value.toString().trimmed();
                if (!text.isEmpty())
                {
                    values.append(text);
                }
            }
            return values;
        }

        void insertLayerDisplayFields(QJsonObject& object,
                                      const scopeone::core::DocumentLayer& layer,
                                      bool autoStretch)
        {
            object.insert(QStringLiteral("visible"), layer.display.visible);
            object.insert(QStringLiteral("opacityPercent"), layer.display.opacityPercent);
            object.insert(QStringLiteral("gamma"), layer.display.gamma);
            object.insert(QStringLiteral("colormap"), layer.display.colormap);
            object.insert(QStringLiteral("blending"), layer.display.blending);
            object.insert(QStringLiteral("minLevel"), layer.display.levelMin);
            object.insert(QStringLiteral("maxLevel"), layer.display.levelMax);
            object.insert(QStringLiteral("maxPossible"), layer.display.levelDomainMax);
            object.insert(QStringLiteral("autoStretch"), autoStretch);
        }

        QJsonArray layersToJson(const ScopeOneCore* core, const ImageSceneModel* sceneModel)
        {
            QJsonArray layers;
            for (const QString& layerKey : sceneModel->layerIds())
            {
                scopeone::core::DocumentLayer documentLayer;
                if (!sceneModel->findLayer(layerKey, documentLayer))
                {
                    continue;
                }
                QJsonObject layer;
                layer.insert(QStringLiteral("layerKey"), layerKey);
                layer.insert(QStringLiteral("sourceId"), documentLayer.sourceId);
                layer.insert(QStringLiteral("name"), documentLayer.name);
                layer.insert(QStringLiteral("info"), core->layerInfo(layerKey));
                insertLayerDisplayFields(
                    layer, documentLayer, sceneModel->layerAutoStretchEnabled(layerKey));
                layer.insert(QStringLiteral("kind"), ImageSceneModel::layerKindName(documentLayer.kind));
                layer.insert(QStringLiteral("width"), documentLayer.width);
                layer.insert(QStringLiteral("height"), documentLayer.height);
                layers.append(layer);
            }
            return layers;
        }

        QJsonArray markupsToJson(const ImageSceneModel* sceneModel)
        {
            QJsonArray markups;
            for (const ImageSceneModel::Markup& markup : sceneModel->markups())
            {
                markups.append(markupToJson(markup));
            }
            return markups;
        }

        QJsonObject histogramToJson(const scopeone::core::ScopeOneCore::HistogramStats& stats)
        {
            QJsonArray bins;
            for (const int count : stats.histogram)
            {
                bins.append(count);
            }
            QJsonObject object;
            object.insert(QStringLiteral("mean"), stats.mean);
            object.insert(QStringLiteral("min"), stats.minVal);
            object.insert(QStringLiteral("max"), stats.maxVal);
            object.insert(QStringLiteral("stdDev"), stats.stdDev);
            object.insert(QStringLiteral("totalPixels"), stats.totalPixels);
            object.insert(QStringLiteral("bitDepth"), stats.bitDepth);
            object.insert(QStringLiteral("maxValue"), stats.maxValue);
            object.insert(QStringLiteral("autoMinLevel"), stats.autoMinLevel);
            object.insert(QStringLiteral("autoMaxLevel"), stats.autoMaxLevel);
            object.insert(QStringLiteral("bins"), bins);
            return object;
        }

        QJsonObject apiCapabilities()
        {
            QJsonObject groups;
            groups.insert(QStringLiteral("system"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("ping"), QStringLiteral("identify"), QStringLiteral("version"), QStringLiteral("status"),
                QStringLiteral("capabilities"), QStringLiteral("state_snapshot"),
                QStringLiteral("frame_mapping_info"), QStringLiteral("subscribe"),
                QStringLiteral("unsubscribe"), QStringLiteral("action_log"), QStringLiteral("comment"),
                QStringLiteral("log")
            }));
            groups.insert(QStringLiteral("configuration"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("camera_ids"), QStringLiteral("loaded_devices"),
                QStringLiteral("load_config"), QStringLiteral("unload_config"),
                QStringLiteral("config_groups"), QStringLiteral("configs"),
                QStringLiteral("current_config"), QStringLiteral("set_config"),
                QStringLiteral("config_preset"), QStringLiteral("set_config_preset"),
                QStringLiteral("remove_config_preset"), QStringLiteral("rename_config_preset"),
                QStringLiteral("add_config_group"), QStringLiteral("remove_config_group"),
                QStringLiteral("rename_config_group"), QStringLiteral("set_config_group_properties"),
                QStringLiteral("set_light_source"), QStringLiteral("light_sources")
            }));
            groups.insert(QStringLiteral("preview"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("start_preview"), QStringLiteral("stop_preview"),
                QStringLiteral("list_layers"), QStringLiteral("layer_options"),
                QStringLiteral("set_layer_layout"), QStringLiteral("set_visible_layers"),
                QStringLiteral("set_layer_display"), QStringLiteral("auto_layer_levels"),
                QStringLiteral("full_layer_levels"), QStringLiteral("set_layer_auto_stretch"),
                QStringLiteral("get_source_display_transform"),
                QStringLiteral("set_source_display_transform"),
                QStringLiteral("reset_source_display_transform"), QStringLiteral("move_layer"),
                QStringLiteral("remove_static_layer"), QStringLiteral("clear_static_layers")
            }));
            groups.insert(QStringLiteral("markup"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("create_line_markup"), QStringLiteral("create_rect_markup"),
                QStringLiteral("list_markups"), QStringLiteral("update_markup"),
                QStringLiteral("remove_markup"), QStringLiteral("clear_markups")
            }));
            groups.insert(QStringLiteral("analysis"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("get_layer_histogram"), QStringLiteral("get_pixel_value"),
                QStringLiteral("get_line_profile")
            }));
            groups.insert(QStringLiteral("hardware"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("device_properties"), QStringLiteral("device_property_names"),
                QStringLiteral("get_property"), QStringLiteral("set_property"),
                QStringLiteral("read_exposure"), QStringLiteral("set_exposure"),
                QStringLiteral("camera_pixel_size"), QStringLiteral("set_camera_pixel_size"),
                QStringLiteral("get_roi"), QStringLiteral("set_roi"),
                QStringLiteral("set_half_roi"), QStringLiteral("clear_roi"),
                QStringLiteral("xy_stage_devices"), QStringLiteral("z_stage_devices"),
                QStringLiteral("current_xy_stage_device"), QStringLiteral("current_focus_device"),
                QStringLiteral("read_xy_position"), QStringLiteral("read_z_position"),
                QStringLiteral("move_xy_relative"), QStringLiteral("move_z_relative"),
                QStringLiteral("move_xy_to"), QStringLiteral("move_z_to"), QStringLiteral("halt")
            }));
            groups.insert(QStringLiteral("mosaic"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("start_stage_mosaic"), QStringLiteral("stage_mosaic_status"),
                QStringLiteral("cancel_stage_mosaic")
            }));
            groups.insert(QStringLiteral("skills"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("skills"), QStringLiteral("run_skill"),
                QStringLiteral("skill_status"), QStringLiteral("cancel_skill"),
                QStringLiteral("episode_directory"), QStringLiteral("set_episode_directory")
            }));
            groups.insert(QStringLiteral("processing"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("processing_modules"), QStringLiteral("set_processing_bit_depth"),
                QStringLiteral("set_realtime_processing"), QStringLiteral("add_python_script"),
                QStringLiteral("remove_python_script"), QStringLiteral("add_processing_module"),
                QStringLiteral("remove_processing_module"),
                QStringLiteral("set_processing_module_parameters"),
                QStringLiteral("reset_processing_module_state"), QStringLiteral("triggers"),
                QStringLiteral("set_triggers")
            }));
            groups.insert(QStringLiteral("experiment"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("experiment_document"), QStringLiteral("validate_experiment"),
                QStringLiteral("save_experiment"), QStringLiteral("load_experiment"),
                QStringLiteral("start_experiment"), QStringLiteral("experiment_status"),
                QStringLiteral("cancel_experiment"), QStringLiteral("pause_experiment"),
                QStringLiteral("set_hooks"), QStringLiteral("hook_reply")
            }));
            groups.insert(QStringLiteral("recording"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("snap"), QStringLiteral("record"), QStringLiteral("session_info"),
                QStringLiteral("session_close"), QStringLiteral("session_frame"),
                QStringLiteral("latest_raw_frame"),
                QStringLiteral("session_save")
            }));
            groups.insert(QStringLiteral("frame"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("layer_frame"), QStringLiteral("process_frame_mapping"),
                QStringLiteral("show_frame_mapping_as_layer"),
                QStringLiteral("save_frame_mapping")
            }));
            groups.insert(QStringLiteral("imageWorkspace"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("image_windows"), QStringLiteral("open_image_window"),
                QStringLiteral("activate_image_window"), QStringLiteral("close_image_window"),
                QStringLiteral("process_image_window"), QStringLiteral("save_image_window")
            }));

            QJsonObject object;
            object.insert(QStringLiteral("localOnly"), true);
            object.insert(QStringLiteral("requestId"), true);
            object.insert(QStringLiteral("requestMode"), QStringLiteral("sequential"));
            object.insert(QStringLiteral("controlTransport"), QStringLiteral("local_socket"));
            object.insert(QStringLiteral("maxMessageBytes"), static_cast<int>(kMaxMessageBytes));
            object.insert(QStringLiteral("experimentDocumentSchemaVersion"),
                          scopeone::core::kExperimentDocumentSchemaVersion);
            object.insert(QStringLiteral("operationGroups"), groups);
            object.insert(QStringLiteral("longRunningOperations"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("start_experiment"), QStringLiteral("record"), QStringLiteral("snap"),
                QStringLiteral("start_stage_mosaic"), QStringLiteral("run_skill"),
                QStringLiteral("process_image_window"), QStringLiteral("save_image_window")
            }));
            object.insert(QStringLiteral("hardwareMutationOperations"),
                          QJsonArray::fromStringList(kHardwareMutationOperations));
            object.insert(QStringLiteral("filesystemMutationOperations"),
                          QJsonArray::fromStringList(kFilesystemMutationOperations));
            QStringList acquireOperations;
            for (const QString& type : kHardwareMutationOperations + kFilesystemMutationOperations
                                           + QStringList{QStringLiteral("session_close"), QStringLiteral("load_experiment")})
            {
                if (requiredAccess(type) == LocalApiServer::Access::Acquire && !acquireOperations.contains(type))
                {
                    acquireOperations.append(type);
                }
            }
            object.insert(QStringLiteral("acquireOperations"), QJsonArray::fromStringList(acquireOperations));
            object.insert(QStringLiteral("configureOperations"), QJsonArray::fromStringList(kConfigureOperations));
            object.insert(QStringLiteral("destructiveOperations"), QJsonArray::fromStringList(QStringList{
                QStringLiteral("unload_config"), QStringLiteral("remove_static_layer"),
                QStringLiteral("clear_static_layers"), QStringLiteral("remove_markup"),
                QStringLiteral("clear_markups"), QStringLiteral("remove_processing_module"),
                QStringLiteral("load_experiment"), QStringLiteral("cancel_experiment"),
                QStringLiteral("session_close"), QStringLiteral("cancel_stage_mosaic"),
                QStringLiteral("cancel_skill"), QStringLiteral("close_image_window"), QStringLiteral("halt")
            }));
            object.insert(QStringLiteral("frameTransport"), QStringLiteral("shared_memory"));
            object.insert(QStringLiteral("events"), QJsonArray::fromStringList(kEventNames));
            return object;
        }

        QString saveRequestError(const QJsonObject& request)
        {
            if (request.value(QStringLiteral("saveDir")).toString().trimmed().isEmpty())
            {
                return QStringLiteral("Missing saveDir");
            }
            if (request.value(QStringLiteral("baseName")).toString().trimmed().isEmpty())
            {
                return QStringLiteral("Missing baseName");
            }
            const QJsonValue formatValue = request.value(QStringLiteral("format"));
            if (!formatValue.isUndefined())
            {
                if (!formatValue.isString())
                {
                    return QStringLiteral("format must be a string");
                }
                const QString formatName = formatValue.toString().trimmed().toLower();
                if (formatName != QStringLiteral("ome-tiff")
                    && formatName != QStringLiteral("ome-zarr")
                    && formatName != QStringLiteral("tiff")
                    && formatName != QStringLiteral("binary"))
                {
                    return QStringLiteral("Unsupported recording format: %1").arg(formatName);
                }
            }
            return {};
        }

        template <typename SaveTarget>
        void applySaveRequest(const QJsonObject& request, SaveTarget& capturePlan)
        {
            capturePlan.saveDir = request.value(QStringLiteral("saveDir")).toString().trimmed();
            capturePlan.baseName = request.value(QStringLiteral("baseName")).toString().trimmed();
            const QString formatName = request.value(QStringLiteral("format"))
                                           .toString(QStringLiteral("ome-tiff"))
                                           .trimmed()
                                           .toLower();
            if (formatName == QStringLiteral("binary"))
            {
                capturePlan.format = scopeone::core::RecordingFormat::Binary;
            }
            else if (formatName == QStringLiteral("tiff"))
            {
                capturePlan.format = scopeone::core::RecordingFormat::Tiff;
            }
            else if (formatName == QStringLiteral("ome-zarr"))
            {
                capturePlan.format = scopeone::core::RecordingFormat::OmeZarr;
            }
            else
            {
                capturePlan.format = scopeone::core::RecordingFormat::OmeTiff;
            }
            capturePlan.enableCompression = request.value(QStringLiteral("compression")).toBool(false);
            capturePlan.compressionLevel = request.value(QStringLiteral("compressionLevel")).toInt(6);
        }

        // Resolves a request camera target against loaded cameras
        QStringList resolveCameraIds(scopeone::core::ScopeOneCore* core, const QString& cameraIdOrAll)
        {
            const QStringList availableCameraIds = core->cameraIds();
            if (availableCameraIds.isEmpty())
            {
                return {};
            }

            const QString target = cameraIdOrAll.trimmed();
            if (target.isEmpty())
            {
                return {};
            }
            if (target.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0)
            {
                return availableCameraIds;
            }
            if (!availableCameraIds.contains(target))
            {
                return {};
            }
            return QStringList{target};
        }

        QJsonArray triggersToJson(const QList<scopeone::core::ScopeOneCore::Trigger>& triggers)
        {
            using Trigger = scopeone::core::ScopeOneCore::Trigger;
            QJsonArray array;
            for (const Trigger& trigger : triggers)
            {
                QJsonObject item;
                item.insert(QStringLiteral("measurement"), trigger.measurement);
                item.insert(QStringLiteral("cameraId"), trigger.cameraId);
                item.insert(QStringLiteral("compare"), trigger.compare == Trigger::Compare::Above
                                                           ? QStringLiteral("above")
                                                           : QStringLiteral("below"));
                item.insert(QStringLiteral("threshold"), trigger.threshold);
                item.insert(QStringLiteral("action"),
                            scopeone::core::ScopeOneCore::triggerActionName(trigger.action));
                if (trigger.action == Trigger::Action::Record)
                {
                    item.insert(QStringLiteral("frames"), trigger.frames);
                    item.insert(QStringLiteral("preTriggerFrames"), trigger.preTriggerFrames);
                }
                else if (trigger.action == Trigger::Action::ApplyPreset)
                {
                    item.insert(QStringLiteral("group"), trigger.group);
                    item.insert(QStringLiteral("preset"), trigger.preset);
                }
                item.insert(QStringLiteral("cooldownMs"), trigger.cooldownMs);
                array.append(item);
            }
            return array;
        }

        bool triggersFromJson(const QJsonValue& value,
                              QList<scopeone::core::ScopeOneCore::Trigger>& triggers,
                              QString& errorMessage)
        {
            using Trigger = scopeone::core::ScopeOneCore::Trigger;
            if (!value.isArray())
            {
                errorMessage = QStringLiteral("triggers must be an array");
                return false;
            }
            const QJsonArray array = value.toArray();
            for (qsizetype index = 0; index < array.size(); ++index)
            {
                const QJsonObject item = array.at(index).toObject();
                Trigger trigger;
                trigger.measurement = item.value(QStringLiteral("measurement")).toString();
                trigger.cameraId = item.value(QStringLiteral("cameraId")).toString();
                const QString compare = item.value(QStringLiteral("compare")).toString(QStringLiteral("above"));
                const QString action = item.value(QStringLiteral("action")).toString();
                if ((compare != QStringLiteral("above") && compare != QStringLiteral("below"))
                    || !scopeone::core::ScopeOneCore::triggerActionFromName(action, trigger.action))
                {
                    errorMessage = QStringLiteral("Trigger %1 needs compare above or below and action "
                                                  "record, apply_preset or stop_preview").arg(index);
                    return false;
                }
                trigger.compare = compare == QStringLiteral("above") ? Trigger::Compare::Above
                                                                     : Trigger::Compare::Below;
                trigger.threshold = item.value(QStringLiteral("threshold")).toDouble();
                trigger.frames = item.value(QStringLiteral("frames")).toInt(trigger.frames);
                trigger.preTriggerFrames = item.value(QStringLiteral("preTriggerFrames")).toInt(trigger.preTriggerFrames);
                trigger.group = item.value(QStringLiteral("group")).toString();
                trigger.preset = item.value(QStringLiteral("preset")).toString();
                trigger.cooldownMs = item.value(QStringLiteral("cooldownMs")).toDouble(trigger.cooldownMs);
                triggers.append(trigger);
            }
            return true;
        }

        // Parses the convenience recording request without starting acquisition
        bool recordingPlanFromRequest(scopeone::core::ScopeOneCore* core,
                                      const QJsonObject& request,
                                      scopeone::core::ExperimentPlan& plan,
                                      int& timeoutMs,
                                      QString& errorMessage)
        {
            const QJsonValue framesValue = request.value(QStringLiteral("frames"));
            if (!framesValue.isDouble()
                || std::trunc(framesValue.toDouble()) != framesValue.toDouble()
                || framesValue.toDouble() < static_cast<double>((std::numeric_limits<int>::min)())
                || framesValue.toDouble() > static_cast<double>((std::numeric_limits<int>::max)()))
            {
                errorMessage = QStringLiteral("frames must be an integer");
                return false;
            }
            const QJsonValue cameraValue = request.value(QStringLiteral("camera"));
            if (!cameraValue.isUndefined() && !cameraValue.isString())
            {
                errorMessage = QStringLiteral("camera must be a string");
                return false;
            }

            plan.experimentId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            plan.cameraIds = resolveCameraIds(
                core,
                cameraValue.isUndefined() ? QStringLiteral("All") : cameraValue.toString());
            plan.format = scopeone::core::RecordingFormat::OmeTiff;
            plan.streamToDisk = false;
            plan.framesPerBurst = framesValue.toInt();
            plan.burstMode = false;
            plan.targetBursts = 1;
            plan.enableCompression = false;
            plan.processing = core->processingRecipe();
            timeoutMs = request.value(QStringLiteral("timeoutMs")).toInt(120000);

            const QJsonValue intervalValue = request.value(QStringLiteral("mdaIntervalMs"));
            if (!intervalValue.isUndefined()
                && (!intervalValue.isDouble() || !std::isfinite(intervalValue.toDouble())))
            {
                errorMessage = QStringLiteral("mdaIntervalMs must be a finite number");
                return false;
            }
            plan.mdaIntervalMs = intervalValue.isUndefined() ? 0.0 : intervalValue.toDouble();
            if (!doubleArrayFromJson(request.value(QStringLiteral("zPositions")),
                                     QStringLiteral("zPositions"),
                                     plan.zPositions,
                                     errorMessage)
                || !pointArrayFromJson(request.value(QStringLiteral("positions")),
                                       plan.positions,
                                       errorMessage))
            {
                return false;
            }

            const QJsonValue orderValue = request.value(QStringLiteral("order"));
            if (orderValue.isUndefined())
            {
                return true;
            }
            if (!orderValue.isArray())
            {
                errorMessage = QStringLiteral("order must be an array");
                return false;
            }
            const QJsonArray orderArray = orderValue.toArray();
            plan.order.clear();
            for (qsizetype index = 0; index < orderArray.size(); ++index)
            {
                scopeone::core::RecordingAxis axis;
                if (!orderArray.at(index).isString()
                    || !axisFromName(orderArray.at(index).toString(), axis))
                {
                    errorMessage = QStringLiteral("order[%1] contains an unsupported axis").arg(index);
                    return false;
                }
                plan.order.push_back(axis);
            }
            return true;
        }

        // A frame as a PNG at most sidePx on its longer side, for a client that looks at it rather than
        // measures it. The contrast is stretched as ImageJ's Enhance Contrast does, with 0.35 % of the
        // pixels saturated, half at each end.
        QByteArray framePreviewPng(const scopeone::core::ImageFrame& frame, int sidePx)
        {
            std::vector<quint16> values(static_cast<std::size_t>(frame.width) * frame.height);
            for (int y = 0; y < frame.height; ++y)
            {
                const char* row = frame.bytes.constData() + static_cast<qsizetype>(y) * frame.stride;
                for (int x = 0; x < frame.width; ++x)
                {
                    values[static_cast<std::size_t>(y) * frame.width + x] = frame.isMono16()
                        ? reinterpret_cast<const quint16*>(row)[x]
                        : static_cast<quint8>(row[x]);
                }
            }
            std::vector<quint16> sorted = values;
            const std::size_t clip = static_cast<std::size_t>(sorted.size() * 0.00175);
            std::nth_element(sorted.begin(), sorted.begin() + clip, sorted.end());
            const double low = sorted[clip];
            std::nth_element(sorted.begin(), sorted.end() - 1 - clip, sorted.end());
            const double high = std::max(sorted[sorted.size() - 1 - clip] + 0.0, low + 1.0);

            QImage image(frame.width, frame.height, QImage::Format_Grayscale8);
            for (int y = 0; y < frame.height; ++y)
            {
                uchar* line = image.scanLine(y);
                for (int x = 0; x < frame.width; ++x)
                {
                    const double v = (values[static_cast<std::size_t>(y) * frame.width + x] - low) / (high - low);
                    line[x] = static_cast<uchar>(std::clamp(v, 0.0, 1.0) * 255.0 + 0.5);
                }
            }
            if (std::max(frame.width, frame.height) > sidePx)
            {
                image = image.scaled(sidePx, sidePx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
            QByteArray png;
            QBuffer buffer(&png);
            buffer.open(QIODevice::WriteOnly);
            image.save(&buffer, "PNG");
            return png;
        }

        // Add common frame metadata to a local API response
        // Pixels at the top of the camera's bit depth, which Micro-Manager marks as saturated
        qint64 saturatedPixelCount(const scopeone::core::ImageFrame& frame)
        {
            const int top = (1 << frame.bitsPerSample) - 1;
            qint64 count = 0;
            for (int y = 0; y < frame.height; ++y)
            {
                const char* row = frame.bytes.constData() + static_cast<qsizetype>(y) * frame.stride;
                if (frame.isMono16())
                {
                    const auto* pixels = reinterpret_cast<const quint16*>(row);
                    count += std::count_if(pixels, pixels + frame.width, [top](quint16 v) { return v >= top; });
                }
                else
                {
                    const auto* pixels = reinterpret_cast<const quint8*>(row);
                    count += std::count_if(pixels, pixels + frame.width, [top](quint8 v) { return v >= top; });
                }
            }
            return count;
        }

        void addFrameMetadata(QJsonObject& response, const scopeone::core::ImageFrame& frame)
        {
            response.insert(QStringLiteral("camera"), frame.cameraId);
            response.insert(QStringLiteral("width"), frame.width);
            response.insert(QStringLiteral("height"), frame.height);
            response.insert(QStringLiteral("stride"), frame.stride);
            response.insert(QStringLiteral("payloadBytes"), QString::number(frame.payloadByteCount()));
            response.insert(QStringLiteral("bitsPerSample"), frame.bitsPerSample);
            response.insert(QStringLiteral("pixelFormat"),
                            frame.isMono16()
                                ? QStringLiteral("Mono16")
                                : QStringLiteral("Mono8"));
            response.insert(QStringLiteral("frameIndex"), QString::number(frame.frameIndex));
            response.insert(QStringLiteral("timestampNs"), QString::number(frame.timestampNs));
            response.insert(QStringLiteral("sourceRoiX"), frame.sourceRoiX);
            response.insert(QStringLiteral("sourceRoiY"), frame.sourceRoiY);
            response.insert(QStringLiteral("sourceRoiWidth"), frame.sourceRoiWidth);
            response.insert(QStringLiteral("sourceRoiHeight"), frame.sourceRoiHeight);
            response.insert(QStringLiteral("sourceRoiValid"), frame.hasSourceRoi());
            response.insert(QStringLiteral("saturatedPixels"), saturatedPixelCount(frame));
        }

        QJsonArray savedFramePaths(
            const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
        {
            QJsonArray paths;
            const auto& files = session->outputFiles();
            for (const QString& cameraId : session->recordedCameraIds())
            {
                const auto it = files.constFind(cameraId);
                if (it != files.constEnd() && !it.value().rawPath.isEmpty())
                {
                    paths.append(it.value().rawPath);
                }
            }
            return paths;
        }

        scopeone::core::ImageFrame publishExternalApiFrame(
            scopeone::core::ScopeOneCore* core,
            const scopeone::core::ImageFrame& frame,
            QString& errorMessage)
        {
            const QString sourceId = frame.cameraId.trimmed().isEmpty()
                                         ? QStringLiteral("frame_mapping")
                                         : frame.cameraId.trimmed();
            scopeone::core::ImageFrame graphFrame = core->publishExternalFrame(sourceId, frame);
            if (!graphFrame.isValid())
            {
                errorMessage = QStringLiteral("Failed to publish external frame");
            }
            return graphFrame;
        }

    } // namespace

    // Named by process and number, as two running ScopeOnes had their frame memory under one name
    LocalApiServer::FrameMemory::FrameMemory()
    {
        static quint64 count = 0;
        const QString key = QStringLiteral("so.api.%1.%2").arg(QCoreApplication::applicationPid()).arg(++count);
#if defined(_WIN32)
        m_name = key;
        m_handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      static_cast<DWORD>(kFrameMappingSize),
                                      reinterpret_cast<LPCWSTR>(m_name.utf16()));
        if (m_handle)
        {
            m_view = static_cast<uchar*>(MapViewOfFile(m_handle, FILE_MAP_ALL_ACCESS, 0, 0, kFrameMappingSize));
        }
#else
        m_name = QLatin1Char('/') + key;
        const QByteArray name = m_name.toLatin1();
        // A crashed ScopeOne that had the same process id left its memory behind, and macOS sizes a
        // POSIX shared memory object only once
        ::shm_unlink(name.constData());
        const int fd = ::shm_open(name.constData(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd >= 0)
        {
            if (::ftruncate(fd, kFrameMappingSize) == 0)
            {
                void* const view = ::mmap(nullptr, kFrameMappingSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (view != MAP_FAILED) m_view = static_cast<uchar*>(view);
            }
            ::close(fd);
        }
#endif
        if (!m_view)
        {
            qWarning().noquote() << QStringLiteral("ScopeOne API frame memory %1 could not be created").arg(m_name);
        }
    }

    LocalApiServer::FrameMemory::~FrameMemory()
    {
#if defined(_WIN32)
        if (m_view) UnmapViewOfFile(m_view);
        if (m_handle) CloseHandle(m_handle);
#else
        if (m_view) ::munmap(m_view, kFrameMappingSize);
        ::shm_unlink(m_name.toLatin1().constData());
#endif
    }

    // Made when a connection first uses it, as most connections never ask for a frame
    std::shared_ptr<LocalApiServer::FrameMemory> LocalApiServer::frameMemory(QLocalSocket* socket)
    {
        std::shared_ptr<FrameMemory>& memory = m_frameMemories[socket];
        if (!memory) memory = std::make_shared<FrameMemory>();
        return memory;
    }

    // Starts the local API pipe server
    LocalApiServer::LocalApiServer(scopeone::core::ScopeOneCore* core, QObject* parent)
        : QObject(parent)
          , m_scopeonecore(core)
          , m_sceneModel(core->imageSceneModel())
          , m_server(new QLocalServer(this))
          , m_watchdog(new QTimer(this))
    {
        m_taskPool.setMaxThreadCount(1);
        QLocalServer::removeServer(kServerName);
        connect(m_server, &QLocalServer::newConnection,
                this, &LocalApiServer::handleNewConnection);

        connect(core, &scopeone::core::ScopeOneCore::configurationLoadFinished,
                this, [this](bool success,
                             const scopeone::core::ScopeOneCore::LoadConfigResult&,
                             const QString& errorMessage)
                {
                    m_configPath = m_scopeonecore->loadedConfigurationPath();
                    QJsonObject data;
                    data.insert(QStringLiteral("path"), m_configPath);
                    data.insert(QStringLiteral("success"), success);
                    data.insert(QStringLiteral("error"), errorMessage);
                    publishEvent(QStringLiteral("config_loaded"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::configurationUnloadFinished,
                this, [this](bool success, const QString& errorMessage)
                {
                    QJsonObject data;
                    data.insert(QStringLiteral("path"), m_configPath);
                    data.insert(QStringLiteral("success"), success);
                    data.insert(QStringLiteral("error"), errorMessage);
                    m_configPath.clear();
                    publishEvent(QStringLiteral("config_unloaded"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::previewStateChanged,
                this, [this](bool running)
                {
                    QJsonObject data;
                    data.insert(QStringLiteral("running"), running);
                    data.insert(QStringLiteral("cameraIds"),
                                QJsonArray::fromStringList(m_scopeonecore->runningPreviewCameraIds()));
                    // Core signals a preview change from the camera and again from start or stop,
                    // which sent every preview_state twice
                    if (data == m_lastPreviewState)
                    {
                        return;
                    }
                    m_lastPreviewState = data;
                    publishEvent(QStringLiteral("preview_state"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::stageMoveFinished,
                this, [this](quint64, const QString& device, bool success, const QString& errorMessage, const QJsonObject&)
                {
                    QJsonObject data;
                    data.insert(QStringLiteral("device"), device);
                    data.insert(QStringLiteral("success"), success);
                    data.insert(QStringLiteral("error"), errorMessage);
                    publishEvent(QStringLiteral("stage_moved"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::recordingStateChanged,
                this, [this](bool recording)
                {
                    if (!recording)
                    {
                        return;
                    }
                    QJsonObject data;
                    data.insert(QStringLiteral("experimentId"), m_scopeonecore->activeExperimentId());
                    data.insert(QStringLiteral("state"),
                                scopeone::core::experimentRunStateName(
                                    scopeone::core::ExperimentRunState::Running));
                    publishEvent(QStringLiteral("experiment_state"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::recordingStopped,
                this, [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                {
                    QJsonObject data;
                    data.insert(QStringLiteral("experimentId"), session->capturePlan().experimentId);
                    data.insert(QStringLiteral("state"),
                                scopeone::core::experimentRunStateName(session->runState()));
                    data.insert(QStringLiteral("error"), session->experimentDocument().errorMessage);
                    data.insert(QStringLiteral("paths"), savedFramePaths(session));
                    publishEvent(QStringLiteral("experiment_state"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::timePointFinished,
                this, [this](int timeIndex, int timeCount)
                {
                    QJsonObject data;
                    data.insert(QStringLiteral("experimentId"), m_scopeonecore->activeExperimentId());
                    data.insert(QStringLiteral("timeIndex"), timeIndex);
                    data.insert(QStringLiteral("timeCount"), timeCount);
                    publishEvent(QStringLiteral("time_point"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::skillFinished,
                this, [this](const scopeone::core::ScopeOneCore::SkillStatus& status)
                {
                    publishEvent(QStringLiteral("skill_state"), skillStatusToJson(status));
                });
        connect(core, &scopeone::core::ScopeOneCore::halted,
                this, [this](const QString& reason)
                {
                    publishEvent(QStringLiteral("halted"), {{QStringLiteral("reason"), reason}});
                });
        m_watchdog->setSingleShot(true);
        connect(m_watchdog, &QTimer::timeout, this, &LocalApiServer::checkWatchdog);
        // Queued, as a preview stops for a moment while a setting of its camera changes
        connect(core, &scopeone::core::ScopeOneCore::previewStateChanged,
                this, &LocalApiServer::dropEndedStarts, Qt::QueuedConnection);
        connect(core, &scopeone::core::ScopeOneCore::skillFinished,
                this, &LocalApiServer::dropEndedStarts, Qt::QueuedConnection);
        connect(core, &scopeone::core::ScopeOneCore::stageMosaicFinished,
                this, &LocalApiServer::dropEndedStarts, Qt::QueuedConnection);
        connect(core, &scopeone::core::ScopeOneCore::recordingSessionSaveFinished,
                this, [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                {
                    QJsonObject data;
                    data.insert(QStringLiteral("sessionId"), session->capturePlan().experimentId);
                    data.insert(QStringLiteral("success"), session->isSaved());
                    data.insert(QStringLiteral("message"), session->saveMessage());
                    data.insert(QStringLiteral("paths"), savedFramePaths(session));
                    publishEvent(QStringLiteral("recording_saved"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::recordingSessionCameraSaveFinished,
                this, [this](const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session,
                             const QString& cameraId,
                             bool success,
                             const QString& message)
                {
                    QJsonObject data;
                    data.insert(QStringLiteral("sessionId"), session->capturePlan().experimentId);
                    data.insert(QStringLiteral("cameraId"), cameraId);
                    data.insert(QStringLiteral("success"), success);
                    data.insert(QStringLiteral("message"), message);
                    publishEvent(QStringLiteral("recording_saved"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::measurementsReady,
                this, &LocalApiServer::publishMeasurement);
        // Queued, as an entry can be written on any thread, and a write that fails on a socket
        // logs again
        connect(scopeone::core::Log::instance(), &scopeone::core::Log::entryAdded,
                this, [this](const scopeone::core::LogEntry& entry)
                {
                    publishEvent(QStringLiteral("log"), scopeone::core::Log::toJson(entry));
                }, Qt::QueuedConnection);
        connect(core, &scopeone::core::ScopeOneCore::triggerFired,
                this, [this](int index, const QVariantMap& measurement, const QString& action,
                             bool success, const QString& errorMessage)
                {
                    QJsonObject data;
                    data.insert(QStringLiteral("index"), index);
                    data.insert(QStringLiteral("measurement"), QJsonObject::fromVariantMap(measurement));
                    data.insert(QStringLiteral("action"), action);
                    data.insert(QStringLiteral("success"), success);
                    data.insert(QStringLiteral("error"), errorMessage);
                    publishEvent(QStringLiteral("trigger_fired"), data);
                });
        connect(core, &scopeone::core::ScopeOneCore::propertyChanged,
                this, [this](const QString& device, const QString& property, const QString& value)
                {
                    publishEvent(QStringLiteral("property_changed"), {{QStringLiteral("device"), device},
                                                                      {QStringLiteral("property"), property},
                                                                      {QStringLiteral("value"), value}});
                });
        connect(core, &scopeone::core::ScopeOneCore::exposureChanged,
                this, [this](const QString& cameraId, double exposureMs)
                {
                    publishEvent(QStringLiteral("exposure_changed"), {{QStringLiteral("cameraId"), cameraId},
                                                                      {QStringLiteral("exposureMs"), exposureMs}});
                });
        connect(core, &scopeone::core::ScopeOneCore::configGroupChanged,
                this, [this](const QString& group, const QString& config)
                {
                    publishEvent(QStringLiteral("config_group_changed"), {{QStringLiteral("group"), group},
                                                                          {QStringLiteral("config"), config}});
                });
        connect(core, &scopeone::core::ScopeOneCore::pixelSizeChanged,
                this, [this](const QString& cameraId, double pixelSizeUm)
                {
                    publishEvent(QStringLiteral("pixel_size_changed"), {{QStringLiteral("cameraId"), cameraId},
                                                                        {QStringLiteral("pixelSizeUm"), pixelSizeUm}});
                });
        connect(core, &scopeone::core::ScopeOneCore::snapFinished,
                this, [this](const QString& snapId,
                             const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session,
                             const QString&)
                {
                    if (!session)
                    {
                        return;
                    }
                    publishEvent(QStringLiteral("image_snapped"),
                                 {{QStringLiteral("sessionId"), snapId},
                                  {QStringLiteral("cameraIds"), QJsonArray::fromStringList(session->recordedCameraIds())}});
                });
        connect(core, &scopeone::core::ScopeOneCore::hookRequested,
                this, [this](quint64 hookId, const QString& point, const QVariantMap& data)
                {
                    // The hooks were turned off while the request was queued, which already let
                    // the event continue
                    if (!m_hookOwner)
                    {
                        return;
                    }
                    QJsonObject payload = QJsonObject::fromVariantMap(data);
                    payload.insert(QStringLiteral("hookId"), static_cast<double>(hookId));
                    payload.insert(QStringLiteral("experimentId"), m_scopeonecore->activeExperimentId());
                    QJsonObject message;
                    message.insert(QStringLiteral("event"), point);
                    message.insert(QStringLiteral("time"),
                                   QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
                    message.insert(QStringLiteral("data"), payload);
                    sendResponse(m_hookOwner, message);
                });

        if (!m_server->listen(kServerName))
        {
            qWarning().noquote()
                << QStringLiteral(
                    "ScopeOne local API server failed to listen on '%1': %2. Another ScopeOne instance may already be running.")
                .arg(kServerName, m_server->errorString());
        }
        else
        {
            qInfo().noquote()
                << QStringLiteral("ScopeOne local API server listening on '%1'")
                .arg(m_server->fullServerName());
        }
    }

    LocalApiServer::~LocalApiServer()
    {
        m_taskPool.waitForDone();
    }

    // Accepts pending local API socket connections
    void LocalApiServer::handleNewConnection()
    {
        while (QLocalSocket* socket = m_server->nextPendingConnection())
        {
            connect(socket, &QLocalSocket::readyRead,
                    this, [this, socket]() { handleSocketReadyRead(socket); });
            connect(socket, &QLocalSocket::disconnected,
                    this, [this, socket]() { handleSocketDisconnected(socket); });
            // An event written to another socket can disconnect it while a request of this socket
            // holds its read buffer, and removing from the hash then moved that buffer, so the
            // buffer is removed only when the socket is deleted.
            connect(socket, &QObject::destroyed,
                    this, [this, socket]()
                    {
                        m_readBuffers.remove(socket);
                        m_frameMemories.remove(socket);
                    });
        }
    }

    // Reads and dispatches framed JSON messages from one socket
    void LocalApiServer::handleSocketReadyRead(QLocalSocket* socket)
    {
        m_readBuffers[socket] += socket->readAll();

        // A request can spin an event loop in which other sockets connect and the hash of the
        // buffers grows, so a reference to this socket's buffer held over the loop dangled. The
        // buffer is looked up again for every message.
        const QPointer<QLocalSocket> guardedSocket(socket);
        while (guardedSocket)
        {
            QJsonObject request;
            const DecodeResult result = tryDecodeMessage(m_readBuffers[socket], request);
            if (result == DecodeResult::Incomplete)
            {
                return;
            }
            if (result == DecodeResult::Error)
            {
                sendResponse(socket, makeResponse(QStringLiteral("error"), false));
                socket->disconnectFromServer();
                return;
            }

            const QJsonValue requestId = request.value(QStringLiteral("requestId"));
            const QString requestType = request.value(QStringLiteral("type")).toString().trimmed();
            const LocalApiServer::Access needed = requiredAccess(m_scopeonecore, request);
            const QStringList previewing = requestType == QStringLiteral("start_preview")
                ? m_scopeonecore->runningPreviewCameraIds()
                : QStringList{};
            ++m_requestsInFlight[socket];
            restartWatchdog();
            // Every client logged as api, so with two agents connected the log did not tell which one acted
            const QString clientName = m_clientNames.value(socket);
            const QString origin = clientName.isEmpty() ? QStringLiteral("api") : QStringLiteral("api:") + clientName;
            const auto answered = std::make_shared<bool>(false);
            const ResponseCallback finish = [this, guardedSocket, request, requestId, origin, answered](
                QJsonObject response)
            {
                *answered = true;
                const auto inFlight = m_requestsInFlight.find(guardedSocket);
                if (inFlight != m_requestsInFlight.end())
                {
                    --*inFlight;
                }
                restartWatchdog();
                logRequest(origin, request, response);
                if (guardedSocket)
                {
                    sendRequestResponse(guardedSocket, std::move(response), requestId);
                }
            };
            // The request is logged by logRequest, so the Core methods it calls log nothing
            const scopeone::core::ScopeOneCore::ActionScope scope;
            QJsonObject response;
            if (!requestId.isUndefined() && !requestId.isString() && !requestId.isDouble())
            {
                response = makeResponse(requestType, false);
                response.insert(QStringLiteral("error"), QStringLiteral("requestId must be a string or number"));
            }
            else if (needed > m_access)
            {
                response = errorResponse(requestType,
                                         QStringLiteral("%1 needs %2 access; the operator gave the Local API %3 access")
                                             .arg(requestType, accessName(needed), accessName(m_access)));
            }
            else if (kHaltedOperations.contains(requestType) && !m_scopeonecore->haltReason().isEmpty())
            {
                response = errorResponse(requestType,
                                         QStringLiteral("ScopeOne halted (%1); the operator resets the halt in ScopeOne")
                                             .arg(m_scopeonecore->haltReason()));
            }
            else if (requestType == QStringLiteral("subscribe")
                     || requestType == QStringLiteral("unsubscribe"))
            {
                response = updateSubscription(socket, request);
            }
            else if (requestType == QStringLiteral("hook_reply"))
            {
                response = replyHook(socket, request);
            }
            else if (requestType == QStringLiteral("identify"))
            {
                m_clientNames.insert(socket, request.value(QStringLiteral("client")).toString().trimmed());
                response = makeResponse(requestType, true);
            }
            // Before the configuration guard, as the owner turning the hooks off during a load was
            // refused and every event of a waiting experiment ran into the hook timeout
            else if (requestType == QStringLiteral("set_hooks"))
            {
                response = setHooks(socket, request);
            }
            // record answers only when the recording ends, and a client waiting for that answer
            // does not answer the hooks of its events, so each event would wait for the timeout
            else if ((requestType == QStringLiteral("record") || requestType == QStringLiteral("snap"))
                     && socket == m_hookOwner)
            {
                response = errorResponse(requestType,
                                         QStringLiteral("This connection holds the hooks; record from another "
                                                        "connection, or start_experiment and answer the hooks"));
            }
            else if (m_scopeonecore->configurationOperationRunning()
                     && requestType != QStringLiteral("ping")
                     && requestType != QStringLiteral("version")
                     && requestType != QStringLiteral("capabilities")
                     && requestType != QStringLiteral("status")
                     // Refused here, a halt during a load was lost
                     && requestType != QStringLiteral("halt")
                     && requestType != QStringLiteral("state_snapshot")
                     && requestType != QStringLiteral("frame_mapping_info")
                     && requestType != QStringLiteral("action_log")
                     && requestType != QStringLiteral("log"))
            {
                response = makeResponse(requestType, false);
                response.insert(QStringLiteral("error"),
                                QStringLiteral("A configuration operation is still running"));
            }
            else
            {
                const QHash<QString, bool> lights = requestedLights(request);
                const bool async = processAsyncRequest(socket, request, finish);
                if (!async)
                {
                    response = processRequest(socket, request);
                }
                registerClientLights(lights, requestedLights(request));
                // Any request armed the watchdog, which then halted what the operator started. A request
                // that starts something is answered with success, or later when what it started ends.
                if (async ? !*answered : response.value(QStringLiteral("ok")).toBool())
                {
                    registerClientStart(request, previewing);
                }
                if (async)
                {
                    continue;
                }
            }
            finish(response);
        }
    }

    std::optional<LocalApiServer::Access> LocalApiServer::accessFromName(const QString& name)
    {
        if (name == QStringLiteral("observe")) return Access::Observe;
        if (name == QStringLiteral("acquire")) return Access::Acquire;
        if (name == QStringLiteral("configure")) return Access::Configure;
        return std::nullopt;
    }

    QString LocalApiServer::accessName(Access access)
    {
        switch (access)
        {
        case Access::Observe: return QStringLiteral("observe");
        case Access::Acquire: return QStringLiteral("acquire");
        case Access::Configure: return QStringLiteral("configure");
        }
        return {};
    }

    void LocalApiServer::setAccess(Access access)
    {
        m_access = access;
    }

    // Started again by every request, while the cfg sets ScopeOneWatchdog
    void LocalApiServer::restartWatchdog()
    {
        const std::optional<double> seconds = m_scopeonecore->watchdogS();
        if (!seconds)
        {
            m_watchdog->stop();
            return;
        }
        m_watchdog->start(static_cast<int>(*seconds * 1000.0));
    }

    // A request that waits for its answer, such as record, is a client still there. Without one,
    // what a client started is stopped, as nobody watches it any more.
    void LocalApiServer::checkWatchdog()
    {
        if (std::any_of(m_requestsInFlight.cbegin(), m_requestsInFlight.cend(), [](int count) { return count > 0; }))
        {
            restartWatchdog();
            return;
        }
        // A light that a client left on without a preview was not watched, as nothing acquired
        const bool run = clientStartsRun();
        // An experiment or a skill of the operator gives back at its end the preview or the light of a
        // client that it stopped
        if (!run && (!m_clientPreviews.isEmpty() || !m_clientLights.isEmpty())
            && (!m_scopeonecore->activeExperimentId().isEmpty() || m_scopeonecore->isSkillRunning()))
        {
            restartWatchdog();
            return;
        }
        m_clientPreviews.clear();
        m_clientLights.clear();
        m_clientExperimentId.clear();
        m_clientSkill = false;
        m_clientMosaic = false;
        if (run)
        {
            m_scopeonecore->halt(QStringLiteral("No Local API request came for %1 s, the ScopeOneWatchdog of the "
                                                "configuration")
                                     .arg(m_watchdog->interval() / 1000.0));
        }
    }

    // Notes what a request that succeeded has started. previewing are the cameras that ran before it.
    void LocalApiServer::registerClientStart(const QJsonObject& request, const QStringList& previewing)
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        if (type == QStringLiteral("start_preview"))
        {
            for (const QString& cameraId : m_scopeonecore->runningPreviewCameraIds())
            {
                if (!previewing.contains(cameraId)) m_clientPreviews.insert(cameraId);
            }
        }
        else if (type == QStringLiteral("start_experiment") || type == QStringLiteral("record"))
        {
            m_clientExperimentId = m_scopeonecore->activeExperimentId();
        }
        else if (type == QStringLiteral("start_stage_mosaic"))
        {
            m_clientMosaic = true;
        }
        else if (type == QStringLiteral("run_skill"))
        {
            m_clientSkill = true;
        }
    }

    bool LocalApiServer::isLightOn(const ScopeOneCore::LightSource& source) const
    {
        return m_scopeonecore->getPropertyValue(source.enableDevice, source.enableProperty, true) != source.offValue;
    }

    // The lights that a set_property or a set_config request can switch, and whether each is on
    QHash<QString, bool> LocalApiServer::requestedLights(const QJsonObject& request) const
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        QList<ConfigSetting> settings;
        if (type == QStringLiteral("set_property"))
        {
            settings.append({request.value(QStringLiteral("device")).toString().trimmed(),
                             request.value(QStringLiteral("property")).toString().trimmed(), {}});
        }
        else if (type == QStringLiteral("set_config"))
        {
            settings = m_scopeonecore->configPresetSettings(request.value(QStringLiteral("group")).toString().trimmed(),
                                                            request.value(QStringLiteral("config")).toString().trimmed());
        }
        QHash<QString, bool> lights;
        for (const auto& source : m_scopeonecore->lightSources())
        {
            if (!source.enableProperty.isEmpty()
                && std::any_of(settings.cbegin(), settings.cend(), [&source](const auto& setting)
                {
                    return setting.device == source.enableDevice && setting.property == source.enableProperty;
                }))
            {
                lights.insert(source.name, isLightOn(source));
            }
        }
        return lights;
    }

    // A light belongs to the clients from when one switches it on until one switches it off. A preset
    // that failed halfway had switched its light on, and only a request that succeeded was noted.
    void LocalApiServer::registerClientLights(const QHash<QString, bool>& before, const QHash<QString, bool>& after)
    {
        for (auto it = after.cbegin(); it != after.cend(); ++it)
        {
            if (!it.value())
            {
                m_clientLights.remove(it.key());
            }
            else if (!before.value(it.key()))
            {
                m_clientLights.insert(it.key());
            }
        }
    }

    // What a client started and has ended, so that the operator starting the same is not taken for it.
    // An experiment stops the previews and starts them again at its end, and they were no longer
    // watched after it.
    void LocalApiServer::dropEndedStarts()
    {
        m_clientSkill = m_clientSkill && m_scopeonecore->isSkillRunning();
        m_clientMosaic = m_clientMosaic && m_scopeonecore->isStageMosaicRunning();
        if (m_scopeonecore->activeExperimentId().isEmpty())
        {
            const QStringList running = m_scopeonecore->runningPreviewCameraIds();
            m_clientPreviews &= QSet<QString>(running.cbegin(), running.cend());
        }
    }

    // Whether something that a client started runs now, or a light that it switched on is on
    bool LocalApiServer::clientStartsRun() const
    {
        if (m_clientSkill || m_clientMosaic
            || (!m_clientExperimentId.isEmpty() && m_clientExperimentId == m_scopeonecore->activeExperimentId()))
        {
            return true;
        }
        const QStringList running = m_scopeonecore->runningPreviewCameraIds();
        if (m_clientPreviews.intersects(QSet<QString>(running.cbegin(), running.cend())))
        {
            return true;
        }
        for (const auto& source : m_scopeonecore->lightSources())
        {
            if (m_clientLights.contains(source.name) && isLightOn(source))
            {
                return true;
            }
        }
        return false;
    }

    // Cleans up socket state after disconnect
    void LocalApiServer::handleSocketDisconnected(QLocalSocket* socket)
    {
        // A request of a client that died counted as a client still there until the recording it waited
        // for had ended
        m_requestsInFlight.remove(socket);
        m_subscriptions.remove(socket);
        m_clientNames.remove(socket);
        // Nobody is left to answer, so the experiment runs on without hooks
        if (socket == m_hookOwner)
        {
            m_hookOwner = nullptr;
            m_scopeonecore->setHooks({});
        }
        socket->deleteLater();
    }

    // Gives the hooks to the socket, or turns them off with an empty list
    QJsonObject LocalApiServer::setHooks(QLocalSocket* socket, const QJsonObject& request)
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        // A second connection silently took the hooks, and the client that set them stopped being
        // asked. Only the owner changes them until it turns them off or disconnects.
        if (m_hookOwner && m_hookOwner != socket)
        {
            return errorResponse(type, QStringLiteral("Hooks are held by another connection"));
        }
        QList<scopeone::core::ScopeOneCore::HookPoint> points;
        for (const QJsonValue& value : request.value(QStringLiteral("hooks")).toArray())
        {
            scopeone::core::ScopeOneCore::HookPoint point;
            if (!scopeone::core::ScopeOneCore::hookPointFromName(value.toString(), point))
            {
                return errorResponse(type, QStringLiteral("Unknown hook: %1").arg(value.toString()));
            }
            points.append(point);
        }
        const int timeoutMs = request.value(QStringLiteral("timeoutMs")).toInt(5000);
        if (timeoutMs < 1)
        {
            return errorResponse(type, QStringLiteral("timeoutMs must be positive"));
        }
        m_scopeonecore->setHooks(points, timeoutMs);
        m_hookOwner = points.isEmpty() ? nullptr : socket;
        QJsonObject response = makeResponse(type, true);
        const QJsonObject hooks = hooksToJson(m_scopeonecore);
        for (auto it = hooks.begin(); it != hooks.end(); ++it)
        {
            response.insert(it.key(), it.value());
        }
        return response;
    }

    // Answers the hook request an event waits on
    QJsonObject LocalApiServer::replyHook(QLocalSocket* socket, const QJsonObject& request)
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        // Any connection could answer, and so skip, stop or move the experiment of the client
        // that set the hooks
        if (socket != m_hookOwner)
        {
            return errorResponse(type, QStringLiteral("Hooks are held by another connection"));
        }
        using HookReply = scopeone::core::ScopeOneCore::HookReply;
        HookReply reply;
        const QString action = request.value(QStringLiteral("action")).toString(QStringLiteral("continue"));
        if (action == QStringLiteral("skip"))
        {
            reply.action = HookReply::Action::Skip;
        }
        else if (action == QStringLiteral("stop"))
        {
            reply.action = HookReply::Action::Stop;
        }
        else if (action != QStringLiteral("continue"))
        {
            return errorResponse(type, QStringLiteral("Unknown action: %1").arg(action));
        }
        QString invalid;
        const auto number = [&request, &invalid](const QString& name)
        {
            const QJsonValue value = request.value(name);
            if (value.isUndefined() || value.isNull())
            {
                return std::optional<double>();
            }
            if (!value.isDouble() || !std::isfinite(value.toDouble()))
            {
                invalid = name;
                return std::optional<double>();
            }
            return std::optional<double>(value.toDouble());
        };
        reply.x = number(QStringLiteral("x"));
        reply.y = number(QStringLiteral("y"));
        reply.z = number(QStringLiteral("z"));
        reply.exposureMs = number(QStringLiteral("exposureMs"));
        if (!invalid.isEmpty())
        {
            return errorResponse(type, QStringLiteral("%1 must be a finite number").arg(invalid));
        }
        if (reply.exposureMs && *reply.exposureMs <= 0.0)
        {
            return errorResponse(type, QStringLiteral("exposureMs must be positive"));
        }
        const quint64 hookId = static_cast<quint64>(request.value(QStringLiteral("hookId")).toDouble());
        if (!m_scopeonecore->replyHook(hookId, reply))
        {
            return errorResponse(type, QStringLiteral("No event waits on hook %1").arg(hookId));
        }
        return makeResponse(type, true);
    }

    // Adds or removes events of one socket's subscription. No names subscribes to all events but
    // the log, and unsubscribes from all of them.
    QJsonObject LocalApiServer::updateSubscription(QLocalSocket* socket,
                                                   const QJsonObject& request)
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        QSet<QString> names;
        for (const QJsonValue& value : request.value(QStringLiteral("events")).toArray())
        {
            const QString name = value.toString();
            if (!kEventNames.contains(name))
            {
                return errorResponse(type, QStringLiteral("Unknown event: %1").arg(name));
            }
            names.insert(name);
        }
        if (names.isEmpty())
        {
            names = QSet<QString>(kEventNames.cbegin(), kEventNames.cend());
            // The log sends every message of the application, so it is only sent when named
            if (type == QStringLiteral("subscribe"))
            {
                names.remove(QStringLiteral("log"));
            }
        }

        if (type == QStringLiteral("subscribe"))
        {
            m_subscriptions[socket].unite(names);
        }
        else
        {
            QSet<QString>& events = m_subscriptions[socket];
            events.subtract(names);
            if (events.isEmpty())
            {
                m_subscriptions.remove(socket);
            }
        }
        const QSet<QString> events = m_subscriptions.value(socket);
        QStringList subscribed(events.cbegin(), events.cend());
        subscribed.sort();
        QJsonObject response = makeResponse(type, true);
        response.insert(QStringLiteral("events"), QJsonArray::fromStringList(subscribed));
        return response;
    }

    bool LocalApiServer::hasSubscriber(const QString& event) const
    {
        for (const QSet<QString>& events : m_subscriptions)
        {
            if (events.contains(event))
            {
                return true;
            }
        }
        return false;
    }

    // Writes one event message to every socket subscribed to it
    void LocalApiServer::publishEvent(const QString& event, const QJsonObject& data)
    {
        if (!hasSubscriber(event))
        {
            return;
        }
        QJsonObject message;
        message.insert(QStringLiteral("event"), event);
        message.insert(QStringLiteral("time"),
                       QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
        message.insert(QStringLiteral("data"), data);
        // A failed write can emit disconnected at once, which removes the socket from m_subscriptions,
        // so the sockets are collected before writing instead of writing while iterating the hash.
        QList<QLocalSocket*> sockets;
        for (auto it = m_subscriptions.cbegin(); it != m_subscriptions.cend(); ++it)
        {
            // A write to a closing socket warns, and the warning came back as a log event to the
            // same socket, so only connected sockets get events
            if (it.value().contains(event) && it.key()->state() == QLocalSocket::ConnectedState)
            {
                sockets.append(it.key());
            }
        }
        for (QLocalSocket* socket : sockets)
        {
            sendResponse(socket, message);
        }
    }

    void LocalApiServer::publishMeasurement(const QString& cameraId,
                                            const QString& moduleId,
                                            qint64 frameIndex,
                                            const QVariantList& measurements)
    {
        if (!hasSubscriber(QStringLiteral("measurement")))
        {
            return;
        }
        QJsonObject data;
        data.insert(QStringLiteral("cameraId"), cameraId);
        data.insert(QStringLiteral("moduleId"), moduleId);
        data.insert(QStringLiteral("frameIndex"), frameIndex);
        data.insert(QStringLiteral("measurements"), QJsonArray::fromVariantList(measurements));
        publishEvent(QStringLiteral("measurement"), data);
    }

    // Writes one framed JSON response to a socket
    void LocalApiServer::sendResponse(QLocalSocket* socket, const QJsonObject& response)
    {
        QByteArray message = encodeMessage(response);
        if (message.isEmpty())
        {
            QJsonObject tooLarge = errorResponse(QStringLiteral("error"), QStringLiteral("Control response exceeds 64 MiB"));
            if (response.contains(QStringLiteral("requestId")))
            {
                tooLarge.insert(QStringLiteral("requestId"), response.value(QStringLiteral("requestId")));
            }
            message = encodeMessage(tooLarge);
        }
        socket->write(message);
        socket->flush();
    }

    // Restores request correlation before sending a deferred response
    void LocalApiServer::sendRequestResponse(QLocalSocket* socket,
                                             QJsonObject response,
                                             const QJsonValue& requestId)
    {
        if (!requestId.isUndefined())
        {
            response.insert(QStringLiteral("requestId"), requestId);
        }
        sendResponse(socket, response);
    }

    // Starts Local API operations that must not run in the socket callback
    bool LocalApiServer::processAsyncRequest(QLocalSocket* socket, const QJsonObject& request,
                                             const ResponseCallback& finish)
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        // Loads one frame of a recording session for onFrame, or answers with the error
        const auto requestSessionFrame =
            [this, &request, type, finish](std::function<void(const scopeone::core::ImageFrame&)> onFrame)
        {
            const QString sessionId = request.value(QStringLiteral("sessionId")).toString().trimmed();
            const QString cameraId = request.value(QStringLiteral("camera")).toString().trimmed();
            const int index = request.value(QStringLiteral("index")).toInt(-1);
            const auto session = m_scopeonecore->recordingSession(sessionId);
            const quint64 frameRequestId = m_scopeonecore->requestRecordingSessionFrame(
                session, cameraId, index);
            if (frameRequestId == 0)
            {
                finish(errorResponse(type, session ? QStringLiteral("Invalid frame request")
                                                   : QStringLiteral("Unknown session")));
                return;
            }
            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::recordingSessionFrameReady,
                    context,
                    [context, frameRequestId, onFrame = std::move(onFrame), finish, type](
                        quint64 completedId,
                        const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>&,
                        const QString&,
                        int,
                        const scopeone::core::ImageFrame& frame)
                    {
                        if (completedId != frameRequestId)
                        {
                            return;
                        }
                        if (frame.isValid())
                        {
                            onFrame(frame);
                        }
                        else
                        {
                            finish(errorResponse(type, QStringLiteral("Frame index out of range")));
                        }
                        context->deleteLater();
                    });
        };

        if (type == QStringLiteral("load_config"))
        {
            const QString configPath = request.value(QStringLiteral("configPath")).toString().trimmed();
            if (configPath.isEmpty() || !m_scopeonecore->loadConfiguration(configPath))
            {
                QJsonObject response = makeResponse(type, false);
                response.insert(QStringLiteral("error"),
                                configPath.isEmpty()
                                    ? QStringLiteral("Missing configPath")
                                    : m_scopeonecore->configurationError());
                response.insert(QStringLiteral("state"), m_scopeonecore->configurationState());
                finish(std::move(response));
                return true;
            }

            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::configurationLoadFinished,
                    context,
                    [this, context, finish, type](
                        bool success,
                        const scopeone::core::ScopeOneCore::LoadConfigResult& result,
                        const QString& errorMessage)
                    {
                        QJsonObject response = makeResponse(type, success);
                        response.insert(QStringLiteral("state"), m_scopeonecore->configurationState());
                        response.insert(QStringLiteral("complete"),
                                        m_scopeonecore->configurationState()
                                            == QStringLiteral("loaded"));
                        response.insert(QStringLiteral("cameraIds"),
                                        QJsonArray::fromStringList(result.cameraIds));
                        response.insert(QStringLiteral("failedDevices"),
                                        QJsonArray::fromStringList(result.failedDevices));
                        response.insert(QStringLiteral("successCount"), result.successCount);
                        response.insert(QStringLiteral("failCount"), result.failCount);
                        response.insert(QStringLiteral("skippedCameraCount"),
                                        result.skippedCameraCount);
                        if (!success)
                        {
                            response.insert(QStringLiteral("error"),
                                            errorMessage.isEmpty()
                                                ? QStringLiteral("Failed to load configuration")
                                                : errorMessage);
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            return true;
        }

        if (type == QStringLiteral("unload_config"))
        {
            if (!m_scopeonecore->unloadConfiguration())
            {
                QJsonObject response = makeResponse(type, false);
                response.insert(QStringLiteral("error"), m_scopeonecore->configurationError());
                response.insert(QStringLiteral("state"), m_scopeonecore->configurationState());
                finish(std::move(response));
                return true;
            }

            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::configurationUnloadFinished,
                    context, [this, context, finish, type](bool success, const QString& errorMessage)
                    {
                        QJsonObject response = makeResponse(type, success);
                        response.insert(QStringLiteral("state"), m_scopeonecore->configurationState());
                        response.insert(QStringLiteral("complete"),
                                        m_scopeonecore->configurationState()
                                            == QStringLiteral("unloaded"));
                        if (!success)
                        {
                            response.insert(QStringLiteral("error"),
                                            errorMessage.isEmpty()
                                                ? QStringLiteral("Failed to unload configuration")
                                                : errorMessage);
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            return true;
        }

        const bool xyRelative = type == QStringLiteral("move_xy_relative");
        const bool zRelative = type == QStringLiteral("move_z_relative");
        const bool xyAbsolute = type == QStringLiteral("move_xy_to");
        const bool zAbsolute = type == QStringLiteral("move_z_to");
        if (xyRelative || zRelative || xyAbsolute || zAbsolute)
        {
            const QString device = stringValueOrDefault(
                request,
                QStringLiteral("device"),
                (xyRelative || xyAbsolute)
                    ? m_scopeonecore->currentXYStageDevice()
                    : m_scopeonecore->currentFocusDevice());
            quint64 commandId = 0;
            if (xyRelative)
            {
                commandId = m_scopeonecore->moveXYRelative(
                    device,
                    request.value(QStringLiteral("dx")).toDouble(),
                    request.value(QStringLiteral("dy")).toDouble());
            }
            else if (zRelative)
            {
                commandId = m_scopeonecore->moveZRelative(
                    device, request.value(QStringLiteral("dz")).toDouble());
            }
            else if (xyAbsolute)
            {
                commandId = m_scopeonecore->moveXYTo(
                    device,
                    request.value(QStringLiteral("x")).toDouble(),
                    request.value(QStringLiteral("y")).toDouble());
            }
            else
            {
                commandId = m_scopeonecore->moveZTo(
                    device, request.value(QStringLiteral("z")).toDouble());
            }
            if (commandId == 0)
            {
                finish(errorResponse(type, QStringLiteral("Failed to queue stage move")));
                return true;
            }

            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::stageMoveFinished,
                    context,
                    [context, finish, type, commandId](quint64 completedId,
                                                       const QString&,
                                                       bool success,
                                                       const QString& errorMessage,
                                                       const QJsonObject& position)
                    {
                        if (completedId != commandId)
                        {
                            return;
                        }
                        QJsonObject response = makeResponse(type, success);
                        // A relative move told only the step, so neither the client nor the action
                        // log knew where the stage ended
                        if (success && !position.isEmpty())
                        {
                            response.insert(QStringLiteral("position"), position);
                        }
                        if (!success)
                        {
                            response.insert(QStringLiteral("error"),
                                            errorMessage.isEmpty()
                                                ? QStringLiteral("Stage move failed")
                                                : errorMessage);
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            return true;
        }

        if (type == QStringLiteral("process_frame_mapping"))
        {
            const std::shared_ptr<FrameMemory> memory = frameMemory(socket);
            scopeone::core::ImageFrame inputFrame;
            QString importError;
            const QString cameraId = request.value(QStringLiteral("camera")).toString().trimmed();
            if (!memory->read(cameraId, inputFrame, importError))
            {
                finish(errorResponse(type, importError.isEmpty() ? QStringLiteral("Failed to import frame")
                                                                 : importError));
                return true;
            }
            inputFrame = publishExternalApiFrame(m_scopeonecore, inputFrame, importError);
            if (!inputFrame.isValid())
            {
                finish(errorResponse(type, importError));
                return true;
            }

            auto* watcher = new QFutureWatcher<scopeone::core::ProcessingResult>(this);
            connect(watcher, &QFutureWatcher<scopeone::core::ProcessingResult>::finished,
                    this, [this, watcher, finish, type, memory]()
            {
                auto processed = watcher->result();
                QJsonObject response = makeResponse(type, false);
                QString errorMessage = processed.error;
                if (processed.frame.isValid())
                {
                    processed.frame = publishExternalApiFrame(
                        m_scopeonecore, processed.frame, errorMessage);
                }
                scopeone::core::ImageFrame exportedFrame;
                if (!processed.frame.isValid()
                    || !memory->write(processed.frame, exportedFrame, errorMessage))
                {
                    response.insert(QStringLiteral("error"),
                                    errorMessage.isEmpty()
                                        ? QStringLiteral("Failed to process frame")
                                        : errorMessage);
                }
                else
                {
                    response = makeResponse(type, true);
                    response.insert(QStringLiteral("mappingName"), memory->name());
                    response.insert(QStringLiteral("mappingSize"), kFrameMappingSize);
                    addFrameMetadata(response, exportedFrame);
                    // Each with the id of its module as module, as the measurement events of live processing
                    response.insert(QStringLiteral("measurements"),
                                    QJsonArray::fromVariantList(processed.measurements));
                }
                finish(std::move(response));
                watcher->deleteLater();
            });
            watcher->setFuture(QtConcurrent::run(
                &m_taskPool,
                [this, inputFrame]()
                {
                    return m_scopeonecore->processFrame(inputFrame);
                }));
            return true;
        }

        const int framePreviewPx = request.value(QStringLiteral("previewPx")).toInt(0);
        if ((type == QStringLiteral("latest_raw_frame") || type == QStringLiteral("layer_frame")) && framePreviewPx > 0)
        {
            QString layerKey;
            QString errorMessage;
            const scopeone::core::ImageFrame frame = requestedFrame(request, layerKey, errorMessage);
            if (!frame.isValid())
            {
                finish(errorResponse(type, errorMessage));
                return true;
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layerKey"), layerKey);
            sendFramePreview(std::move(response), frame, framePreviewPx, finish);
            return true;
        }

        if (type == QStringLiteral("session_frame"))
        {
            const auto memory = framePreviewPx > 0 ? nullptr : frameMemory(socket);
            requestSessionFrame([this, finish, type, previewPx = framePreviewPx, memory](const scopeone::core::ImageFrame& frame)
            {
                if (previewPx > 0)
                {
                    sendFramePreview(makeResponse(type, true), frame, previewPx, finish);
                    return;
                }
                QJsonObject response = makeResponse(type, false);
                QString errorMessage;
                const auto graphFrame = publishExternalApiFrame(m_scopeonecore, frame, errorMessage);
                scopeone::core::ImageFrame exportedFrame;
                if (!graphFrame.isValid()
                    || !memory->write(graphFrame, exportedFrame, errorMessage))
                {
                    response.insert(QStringLiteral("error"), errorMessage);
                }
                else
                {
                    response = makeResponse(type, true);
                    response.insert(QStringLiteral("mappingName"), memory->name());
                    response.insert(QStringLiteral("mappingSize"), kFrameMappingSize);
                    addFrameMetadata(response, exportedFrame);
                }
                finish(std::move(response));
            });
            return true;
        }

        if (type == QStringLiteral("record"))
        {
            scopeone::core::ExperimentPlan plan;
            int timeoutMs = 120000;
            QString errorMessage;
            if (!recordingPlanFromRequest(
                    m_scopeonecore, request, plan, timeoutMs, errorMessage))
            {
                finish(errorResponse(type, errorMessage));
                return true;
            }

            auto* context = new QObject(this);
            const auto completed = std::make_shared<bool>(false);
            auto* timeoutTimer = new QTimer(context);
            timeoutTimer->setSingleShot(true);
            const int waitTimeoutMs = timeoutMs > 0 ? timeoutMs : 120000;
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::recordingStopped,
                    context,
                    [context, timeoutTimer, finish, type, completed,
                     experimentId = plan.experimentId](
                        const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session)
                    {
                        if (!session || session->capturePlan().experimentId != experimentId)
                        {
                            return;
                        }
                        if (*completed)
                        {
                            return;
                        }
                        *completed = true;
                        timeoutTimer->stop();
                        QJsonObject response = makeResponse(type, session->hasRecordedOutput());
                        if (!session->hasRecordedOutput())
                        {
                            response.insert(
                                QStringLiteral("error"),
                                session->saveMessage().isEmpty()
                                    ? QStringLiteral("Recording finished but captured no frames")
                                    : session->saveMessage());
                        }
                        else if (session->streamedToDisk() && !session->isSaved())
                        {
                            response = makeResponse(type, false);
                            response.insert(QStringLiteral("error"),
                                            session->saveMessage().isEmpty()
                                                ? QStringLiteral("Recording writer failed")
                                                : session->saveMessage());
                        }
                        else
                        {
                            response.insert(QStringLiteral("sessionId"), experimentId);
                            response.insert(QStringLiteral("cameraIds"),
                                            QJsonArray::fromStringList(session->recordedCameraIds()));
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            connect(timeoutTimer, &QTimer::timeout, context,
                    [this, context, finish, type, completed,
                     experimentId = plan.experimentId, waitTimeoutMs]()
                    {
                        if (*completed)
                        {
                            return;
                        }
                        *completed = true;
                        QString ignoredError;
                        const scopeone::core::ScopeOneCore::ActionScope scope;
                        m_scopeonecore->cancelExperiment(experimentId, &ignoredError);
                        QJsonObject response = makeResponse(type, false);
                        response.insert(
                            QStringLiteral("error"),
                            QStringLiteral("Recording timed out after %1 ms").arg(waitTimeoutMs));
                        finish(std::move(response));
                        context->deleteLater();
                    });

            scopeone::core::ExperimentDocument document;
            document.plan = plan;
            scopeone::core::filterRecordingPresentation(m_sceneModel->document(), document.layers, document.markups);
            if (!m_scopeonecore->startExperiment(document, &errorMessage))
            {
                if (!*completed)
                {
                    *completed = true;
                    finish(errorResponse(type, errorMessage));
                    context->deleteLater();
                }
                return true;
            }
            if (!*completed)
            {
                timeoutTimer->start(waitTimeoutMs);
            }
            return true;
        }

        if (type == QStringLiteral("snap"))
        {
            const QJsonValue cameraValue = request.value(QStringLiteral("camera"));
            if (!cameraValue.isUndefined() && !cameraValue.isString())
            {
                finish(errorResponse(type, QStringLiteral("camera must be a string")));
                return true;
            }
            const QStringList cameraIds = resolveCameraIds(
                m_scopeonecore, cameraValue.isUndefined() ? QStringLiteral("All") : cameraValue.toString());
            const int waitTimeoutMs = request.value(QStringLiteral("timeoutMs")).toInt(120000);
            QString errorMessage;
            const QString snapId = m_scopeonecore->snap(cameraIds, {}, &errorMessage);
            if (snapId.isEmpty())
            {
                finish(errorResponse(type, errorMessage));
                return true;
            }
            // The frames arrive through the event loop, so the snap cannot end before this connects
            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::snapFinished, context,
                    [context, finish, type, snapId](
                        const QString& finishedId,
                        const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session,
                        const QString& error)
                    {
                        if (finishedId != snapId)
                        {
                            return;
                        }
                        QJsonObject response = makeResponse(type, static_cast<bool>(session));
                        if (session)
                        {
                            response.insert(QStringLiteral("sessionId"), snapId);
                            response.insert(QStringLiteral("cameraIds"),
                                            QJsonArray::fromStringList(session->recordedCameraIds()));
                        }
                        else
                        {
                            response.insert(QStringLiteral("error"), error);
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            QTimer::singleShot(waitTimeoutMs, context, [this, context, finish, type, snapId, waitTimeoutMs]()
            {
                m_scopeonecore->cancelSnap(snapId);
                QJsonObject response = makeResponse(type, false);
                response.insert(QStringLiteral("error"), QStringLiteral("Snap timed out after %1 ms").arg(waitTimeoutMs));
                finish(std::move(response));
                context->deleteLater();
            });
            return true;
        }

        if (type == QStringLiteral("run_skill"))
        {
            const QJsonValue parametersValue = request.value(QStringLiteral("parameters"));
            if (!parametersValue.isUndefined() && !parametersValue.isObject())
            {
                finish(errorResponse(type, QStringLiteral("parameters must be an object")));
                return true;
            }
            QString errorMessage;
            if (!m_scopeonecore->startSkill(request.value(QStringLiteral("skill")).toString().trimmed(),
                                            parametersValue.toObject(), &errorMessage))
            {
                finish(errorResponse(type, errorMessage));
                return true;
            }
            // Answers when the skill ends, as record does, so that a planner needs no second call to
            // learn the result. The skill runs on its own thread and ends through the event loop.
            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::skillFinished, context,
                    [context, finish, type](const scopeone::core::ScopeOneCore::SkillStatus& status)
                    {
                        const bool completed = status.state == scopeone::core::ScopeOneCore::SkillState::Completed;
                        QJsonObject response = makeResponse(type, completed);
                        if (!completed)
                        {
                            response.insert(QStringLiteral("error"), status.message);
                        }
                        response.insert(QStringLiteral("status"), skillStatusToJson(status));
                        finish(std::move(response));
                        context->deleteLater();
                    });
            return true;
        }

        if (type == QStringLiteral("session_save"))
        {
            const QString sessionId = request.value(QStringLiteral("sessionId")).toString().trimmed();
            const auto session = m_scopeonecore->recordingSession(sessionId);
            const QString saveError = saveRequestError(request);
            if (!session || !saveError.isEmpty())
            {
                finish(errorResponse(type, session ? saveError : QStringLiteral("Unknown session")));
                return true;
            }

            scopeone::core::ScopeOneCore::RecordingSaveOptions saveOptions;
            applySaveRequest(request, saveOptions);
            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::recordingSessionSaveFinished,
                    context,
                    [context, finish, type, session](
                        const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& completed)
                    {
                        if (completed != session)
                        {
                            return;
                        }
                        QJsonObject response = makeResponse(type, session->isSaved());
                        if (session->isSaved())
                        {
                            response.insert(QStringLiteral("paths"), savedFramePaths(session));
                        }
                        else
                        {
                            response.insert(QStringLiteral("error"), session->saveMessage());
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            if (!m_scopeonecore->saveRecordingSession(session, saveOptions))
            {
                delete context;
                finish(errorResponse(type, QStringLiteral("Session save is already in progress")));
            }
            return true;
        }

        if (type == QStringLiteral("save_frame_mapping"))
        {
            const QString saveError = saveRequestError(request);
            scopeone::core::ImageFrame frame;
            QString errorMessage;
            if (!saveError.isEmpty()
                || !frameMemory(socket)->read(
                    request.value(QStringLiteral("camera")).toString().trimmed(),
                    frame,
                    errorMessage))
            {
                finish(errorResponse(type, !saveError.isEmpty() ? saveError : errorMessage));
                return true;
            }
            frame = publishExternalApiFrame(m_scopeonecore, frame, errorMessage);
            if (!frame.isValid())
            {
                finish(errorResponse(type, errorMessage));
                return true;
            }

            // The session takes its ID, camera and processing from the frame and Core
            scopeone::core::ExperimentPlan capturePlan;
            applySaveRequest(request, capturePlan);
            const auto session = m_scopeonecore->createFrameSession({frame}, capturePlan);
            if (!session)
            {
                finish(errorResponse(type, QStringLiteral("Failed to create frame session")));
                return true;
            }

            auto* context = new QObject(this);
            connect(m_scopeonecore, &scopeone::core::ScopeOneCore::recordingSessionSaveFinished,
                    context,
                    [context, finish, type, session, frame](
                        const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& completed)
                    {
                        if (completed != session)
                        {
                            return;
                        }
                        QJsonObject response = makeResponse(type, session->isSaved());
                        if (session->isSaved())
                        {
                            response.insert(QStringLiteral("paths"), savedFramePaths(session));
                            addFrameMetadata(response, frame);
                        }
                        else
                        {
                            response.insert(QStringLiteral("error"), session->saveMessage());
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            m_scopeonecore->saveRecordingSession(session);
            return true;
        }

        if (type == QStringLiteral("open_image_window"))
        {
            const auto session = m_scopeonecore->recordingSession(
                request.value(QStringLiteral("sessionId")).toString().trimmed());
            if (!session)
            {
                finish(errorResponse(type, QStringLiteral("Unknown session")));
                return true;
            }

            ImageWorkspace* workspace = m_scopeonecore->imageWorkspace();
            auto* context = new QObject(this);
            auto documentIds = std::make_shared<QStringList>();
            auto completed = std::make_shared<bool>(false);
            // Answers once every opened window shows its first frame
            const auto respondWhenReady = [workspace, context, finish, type, documentIds, completed]()
            {
                if (*completed || documentIds->isEmpty())
                {
                    return;
                }
                for (const QString& documentId : *documentIds)
                {
                    const ImageDocumentInfo document = workspace->document(documentId);
                    if (!document.isValid())
                    {
                        *completed = true;
                        finish(errorResponse(type, QStringLiteral("Image window closed before its first frame loaded")));
                        context->deleteLater();
                        return;
                    }
                    if (!document.ready)
                    {
                        return;
                    }
                }
                *completed = true;
                QJsonObject response = makeResponse(type, true);
                response.insert(QStringLiteral("documentIds"), QJsonArray::fromStringList(*documentIds));
                response.insert(QStringLiteral("activeDocumentId"), workspace->activeDocumentId());
                finish(std::move(response));
                context->deleteLater();
            };
            connect(workspace, &ImageWorkspace::documentsChanged, context, respondWhenReady);
            *documentIds = workspace->openSession(
                session,
                request.value(QStringLiteral("title")).toString(),
                request.value(QStringLiteral("cameraId")).toString());
            if (documentIds->isEmpty())
            {
                *completed = true;
                delete context;
                finish(errorResponse(type, QStringLiteral("Session has no matching image data")));
            }
            else
            {
                respondWhenReady();
            }
            return true;
        }

        if (type == QStringLiteral("process_image_window"))
        {
            ImageWorkspace* workspace = m_scopeonecore->imageWorkspace();
            const QJsonValue completeStackValue = request.value(QStringLiteral("completeStack"));
            const ImageDocumentInfo source = workspace->document(
                request.value(QStringLiteral("documentId")).toString());
            if (!source.isValid()
                || (!completeStackValue.isUndefined() && !completeStackValue.isBool()))
            {
                finish(errorResponse(type, source.isValid() ? QStringLiteral("completeStack must be a boolean")
                                                            : QStringLiteral("Unknown image window")));
                return true;
            }

            auto* context = new QObject(this);
            auto operationId = std::make_shared<quint64>(0);
            connect(workspace, &ImageWorkspace::documentProcessingFinished,
                    context,
                    [workspace, context, finish, type, operationId](
                        quint64 completedId,
                        const QString& outputDocumentId,
                        const QString& errorMessage)
                    {
                        if (completedId != *operationId)
                        {
                            return;
                        }
                        const bool success = errorMessage.isEmpty() && !outputDocumentId.isEmpty();
                        QJsonObject response = makeResponse(type, success);
                        if (success)
                        {
                            response.insert(QStringLiteral("document"),
                                            imageDocumentToJson(workspace->document(outputDocumentId)));
                        }
                        else
                        {
                            response.insert(QStringLiteral("error"),
                                            errorMessage.isEmpty()
                                                ? QStringLiteral("Image processing failed")
                                                : errorMessage);
                        }
                        finish(std::move(response));
                        context->deleteLater();
                    });
            *operationId = workspace->processDocument(source.id, completeStackValue.toBool(false));
            if (*operationId == 0)
            {
                delete context;
                finish(errorResponse(type, QStringLiteral("No image data or processing modules are available")));
            }
            return true;
        }

        if (type == QStringLiteral("save_image_window"))
        {
            ImageWorkspace* workspace = m_scopeonecore->imageWorkspace();
            const ImageDocumentInfo document = workspace->document(
                request.value(QStringLiteral("documentId")).toString());
            const QString saveError = saveRequestError(request);
            if (!document.isValid() || !saveError.isEmpty())
            {
                finish(errorResponse(type, document.isValid() ? saveError : QStringLiteral("Unknown image window")));
                return true;
            }
            ScopeOneCore::RecordingSaveOptions options;
            applySaveRequest(request, options);

            auto* context = new QObject(this);
            connect(workspace, &ImageWorkspace::documentSaveFinished,
                    context,
                    [context, finish, type, documentId = document.id](const QString& completedDocumentId,
                                                                      bool success,
                                                                      const QString& message)
                    {
                        if (completedDocumentId != documentId)
                        {
                            return;
                        }
                        QJsonObject response = makeResponse(type, success);
                        response.insert(QStringLiteral("documentId"), documentId);
                        response.insert(success ? QStringLiteral("message") : QStringLiteral("error"), message);
                        finish(std::move(response));
                        context->deleteLater();
                    });
            if (!workspace->saveDocument(document.id, options))
            {
                delete context;
                finish(errorResponse(type, QStringLiteral("Failed to start image window save")));
            }
            return true;
        }

        return false;
    }

    // The frame a latest_raw_frame or layer_frame request asks for, with the key of its layer
    ImageFrame LocalApiServer::requestedFrame(const QJsonObject& request, QString& layerKey, QString& errorMessage) const
    {
        const bool rawFrameRequest =
            request.value(QStringLiteral("type")).toString().trimmed() == QStringLiteral("latest_raw_frame");
        const QString cameraId = request.value(QStringLiteral("camera")).toString().trimmed();
        layerKey = rawFrameRequest ? ScopeOneCore::rawLayerKey(cameraId)
                                   : request.value(QStringLiteral("layerKey")).toString().trimmed();
        if (layerKey.isEmpty())
        {
            errorMessage = rawFrameRequest ? QStringLiteral("Missing camera") : QStringLiteral("Missing layerKey");
            return {};
        }
        const bool positionRequest = rawFrameRequest && request.contains(QStringLiteral("position"));
        const ImageFrame frame = positionRequest
            ? m_scopeonecore->positionFrame(cameraId, request.value(QStringLiteral("position")).toInt())
            : m_scopeonecore->graphFrame(layerKey);
        if (!frame.isValid())
        {
            errorMessage = positionRequest ? QStringLiteral("No frame of the camera at this position")
                : rawFrameRequest          ? QStringLiteral("No latest raw frame for camera")
                                           : QStringLiteral("Layer has no current frame");
        }
        return frame;
    }

    // Answers with the frame as a PNG, made on the task pool, as sorting the pixels of a full frame for
    // every image a model asked for held up the window
    void LocalApiServer::sendFramePreview(QJsonObject response, const ImageFrame& frame, int sidePx,
                                          const ResponseCallback& finish)
    {
        addFrameMetadata(response, frame);
        QtConcurrent::run(&m_taskPool, [frame, sidePx]()
        {
            return QString::fromLatin1(framePreviewPng(frame, sidePx).toBase64());
        }).then(this, [response, finish](const QString& png) mutable
        {
            response.insert(QStringLiteral("png"), png);
            finish(std::move(response));
        });
    }

    // Dispatch one request through the same synchronous or asynchronous path as the local socket
    void LocalApiServer::dispatchRequest(const QJsonObject& request,
                                         ResponseCallback callback)
    {
        const ResponseCallback finish = [this, request, callback](QJsonObject response)
        {
            logRequest(QStringLiteral("console"), request, response);
            callback(std::move(response));
        };
        const scopeone::core::ScopeOneCore::ActionScope scope;
        // These were only routed for socket connections, so the console called them unknown
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        if (type == QStringLiteral("subscribe") || type == QStringLiteral("unsubscribe")
            || type == QStringLiteral("set_hooks") || type == QStringLiteral("hook_reply"))
        {
            QJsonObject response = makeResponse(type, false);
            response.insert(QStringLiteral("error"),
                            QStringLiteral("%1 belongs to a Local API connection, which receives the events").arg(type));
            finish(response);
            return;
        }
        if (processAsyncRequest(nullptr, request, finish))
        {
            return;
        }
        finish(processRequest(nullptr, request));
    }

    // Adds a finished request that changes the hardware, files or processing pipeline to the Core action log
    void LocalApiServer::logRequest(const QString& origin,
                                    const QJsonObject& request,
                                    const QJsonObject& response)
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        // Hook replies go to the file alone, as a long hooked run filled the list with them and
        // pushed out the settings before it
        const bool hookReply = type == QStringLiteral("hook_reply");
        if (!kHardwareMutationOperations.contains(type) && !kFilesystemMutationOperations.contains(type)
            && !kProcessingMutationOperations.contains(type) && type != QStringLiteral("comment") && !hookReply)
        {
            return;
        }
        QJsonObject parameters = request;
        parameters.remove(QStringLiteral("type"));
        parameters.remove(QStringLiteral("requestId"));
        if (response.contains(QStringLiteral("position")))
        {
            parameters.insert(QStringLiteral("position"), response.value(QStringLiteral("position")));
        }
        if (type == QStringLiteral("halt"))
        {
            parameters.insert(QStringLiteral("reason"), response.value(QStringLiteral("haltReason")));
        }
        m_scopeonecore->logAction(origin,
                                  type,
                                  parameters,
                                  response.value(QStringLiteral("ok")).toBool(),
                                  response.value(QStringLiteral("error")).toString(),
                                  hookReply);
    }

    // Dispatches one local API request object
    QJsonObject LocalApiServer::processRequest(QLocalSocket* socket, const QJsonObject& request)
    {
        const QString type = request.value(QStringLiteral("type")).toString().trimmed();
        if (type.isEmpty())
        {
            return errorResponse(QStringLiteral("error"), QStringLiteral("Missing request type"));
        }

        if (type == QStringLiteral("ping"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("version"), QCoreApplication::applicationVersion());
            response.insert(QStringLiteral("coreVersion"), scopeone::core::ScopeOneCore::getVersion());
            return response;
        }

        if (type == QStringLiteral("action_log"))
        {
            const QString sinceText = request.value(QStringLiteral("since")).toString();
            const QDateTime since = QDateTime::fromString(sinceText, Qt::ISODateWithMs);
            if (!sinceText.isEmpty() && !since.isValid())
            {
                return errorResponse(type, QStringLiteral("since must be an ISO 8601 time"));
            }
            QJsonArray entries;
            for (const auto& entry : m_scopeonecore->actionLog(since))
            {
                entries.append(scopeone::core::ScopeOneCore::actionLogEntryToJson(entry));
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("entries"), entries);
            return response;
        }

        // The comment is the request itself, which logRequest writes to the action log, so what a client
        // saw and why it acted stands beside its actions and goes into the files of later recordings
        if (type == QStringLiteral("comment"))
        {
            if (request.value(QStringLiteral("text")).toString().trimmed().isEmpty())
            {
                return errorResponse(type, QStringLiteral("text is required"));
            }
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("log"))
        {
            const QString sinceText = request.value(QStringLiteral("since")).toString();
            const QDateTime since = QDateTime::fromString(sinceText, Qt::ISODateWithMs);
            if (!sinceText.isEmpty() && !since.isValid())
            {
                return errorResponse(type, QStringLiteral("since must be an ISO 8601 time"));
            }
            const qint64 after = request.value(QStringLiteral("after")).toInteger();
            QJsonArray entries;
            for (const auto& entry : scopeone::core::Log::instance()->entries(since, static_cast<quint64>(std::max<qint64>(after, 0))))
            {
                entries.append(scopeone::core::Log::toJson(entry));
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("entries"), entries);
            return response;
        }

        if (type == QStringLiteral("version"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("version"), QCoreApplication::applicationVersion());
            response.insert(QStringLiteral("coreVersion"), scopeone::core::ScopeOneCore::getVersion());
            return response;
        }

        if (type == QStringLiteral("capabilities"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("capabilities"), apiCapabilities());
            return response;
        }

        if (type == QStringLiteral("status"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("version"), QCoreApplication::applicationVersion());
            response.insert(QStringLiteral("coreVersion"), scopeone::core::ScopeOneCore::getVersion());
            response.insert(QStringLiteral("configurationState"),
                            m_scopeonecore->configurationState());
            response.insert(QStringLiteral("configurationError"),
                            m_scopeonecore->configurationError());
            response.insert(QStringLiteral("configurationOperationRunning"),
                            m_scopeonecore->configurationOperationRunning());
            response.insert(QStringLiteral("configurationPath"),
                            m_scopeonecore->loadedConfigurationPath());
            response.insert(QStringLiteral("configurationComplete"),
                            m_scopeonecore->configurationState() == QStringLiteral("loaded"));
            response.insert(QStringLiteral("failedConfigurationDevices"),
                            QJsonArray::fromStringList(
                                m_scopeonecore->configurationFailedDevices()));
            response.insert(QStringLiteral("cameraIds"), QJsonArray::fromStringList(m_scopeonecore->cameraIds()));
            response.insert(QStringLiteral("loadedDevices"),
                            QJsonArray::fromStringList(m_scopeonecore->loadedDevices()));
            response.insert(QStringLiteral("runningPreviews"),
                            QJsonArray::fromStringList(m_scopeonecore->runningPreviewCameraIds()));
            response.insert(QStringLiteral("processingBitDepth"),
                            static_cast<int>(m_scopeonecore->processingBitDepth()));
            response.insert(QStringLiteral("processingRealTime"),
                            m_scopeonecore->isRealTimeProcessingEnabled());
            response.insert(QStringLiteral("processingModuleCount"),
                            static_cast<int>(m_scopeonecore->processingModules().size()));
            response.insert(QStringLiteral("layers"),
                            QJsonArray::fromStringList(m_sceneModel->layerIds()));
            response.insert(QStringLiteral("visibleLayers"),
                            QJsonArray::fromStringList(m_sceneModel->visibleLayerIds()));
            response.insert(QStringLiteral("layerLayout"),
                            ImageSceneModel::layerLayoutName(m_sceneModel->layerLayout()));
            response.insert(QStringLiteral("stageMosaic"),
                            stageMosaicStatusToJson(m_scopeonecore->stageMosaicStatus()));
            response.insert(QStringLiteral("skill"),
                            skillStatusToJson(m_scopeonecore->skillStatus()));
            response.insert(QStringLiteral("recordingProgress"),
                            recordingProgressToJson(m_scopeonecore->recordingProgress()));
            response.insert(QStringLiteral("recordingWriter"),
                            recordingWriterStatusToJson(m_scopeonecore->recordingWriterStatus()));
            response.insert(QStringLiteral("apiAccess"), accessName(m_access));
            response.insert(QStringLiteral("haltReason"), m_scopeonecore->haltReason());
            response.insert(QStringLiteral("lightExposureS"), m_scopeonecore->lightExposureS());
            if (const std::optional<double> budget = m_scopeonecore->lightBudgetS())
            {
                response.insert(QStringLiteral("lightBudgetS"), *budget);
            }
            if (const std::optional<double> watchdog = m_scopeonecore->watchdogS())
            {
                response.insert(QStringLiteral("watchdogS"), *watchdog);
            }
            return response;
        }

        if (type == QStringLiteral("state_snapshot"))
        {
            QJsonObject application;
            application.insert(QStringLiteral("version"), QCoreApplication::applicationVersion());
            application.insert(QStringLiteral("coreVersion"), scopeone::core::ScopeOneCore::getVersion());

            const QString configPath = m_scopeonecore->loadedConfigurationPath();
            QJsonObject configuration;
            const QString configState = m_scopeonecore->configurationState();
            configuration.insert(QStringLiteral("state"), configState);
            configuration.insert(QStringLiteral("operationRunning"),
                                 m_scopeonecore->configurationOperationRunning());
            configuration.insert(QStringLiteral("loaded"),
                                 configState == QStringLiteral("loaded")
                                     || configState == QStringLiteral("partially_loaded"));
            configuration.insert(QStringLiteral("complete"),
                                 configState == QStringLiteral("loaded"));
            configuration.insert(QStringLiteral("path"), configPath);
            configuration.insert(QStringLiteral("sha256"), m_scopeonecore->loadedConfigurationSha256());
            configuration.insert(QStringLiteral("error"), m_scopeonecore->configurationError());
            configuration.insert(QStringLiteral("failedDevices"),
                                 QJsonArray::fromStringList(
                                     m_scopeonecore->configurationFailedDevices()));

            QJsonObject hardware;
            hardware.insert(QStringLiteral("cameraIds"), QJsonArray::fromStringList(m_scopeonecore->cameraIds()));
            hardware.insert(QStringLiteral("loadedDevices"),
                            QJsonArray::fromStringList(m_scopeonecore->loadedDevices()));
            hardware.insert(QStringLiteral("xyStageDevices"),
                            QJsonArray::fromStringList(m_scopeonecore->xyStageDevices()));
            hardware.insert(QStringLiteral("zStageDevices"),
                            QJsonArray::fromStringList(m_scopeonecore->zStageDevices()));
            hardware.insert(QStringLiteral("currentXYStageDevice"), m_scopeonecore->currentXYStageDevice());
            hardware.insert(QStringLiteral("currentFocusDevice"), m_scopeonecore->currentFocusDevice());
            QJsonArray limits;
            for (const auto& limit : m_scopeonecore->limits())
            {
                limits.append(QJsonObject{{QStringLiteral("device"), limit.device},
                                          {QStringLiteral("property"), limit.property},
                                          {QStringLiteral("min"), limit.min},
                                          {QStringLiteral("max"), limit.max}});
            }
            hardware.insert(QStringLiteral("limits"), limits);

            QJsonObject preview;
            preview.insert(QStringLiteral("runningCameraIds"),
                           QJsonArray::fromStringList(m_scopeonecore->runningPreviewCameraIds()));
            preview.insert(QStringLiteral("layout"), ImageSceneModel::layerLayoutName(m_sceneModel->layerLayout()));
            preview.insert(QStringLiteral("visibleLayerKeys"),
                           QJsonArray::fromStringList(m_sceneModel->visibleLayerIds()));

            QJsonObject scene;
            scene.insert(QStringLiteral("layers"), layersToJson(m_scopeonecore, m_sceneModel));
            scene.insert(QStringLiteral("markups"), markupsToJson(m_sceneModel));

            QJsonObject acquisition;
            acquisition.insert(QStringLiteral("recording"), m_scopeonecore->isRecording());
            const QString activeExperimentId = m_scopeonecore->activeExperimentId();
            const bool cancelRequested = m_scopeonecore->experimentCancelRequested();
            acquisition.insert(QStringLiteral("activeExperimentId"), activeExperimentId);
            acquisition.insert(QStringLiteral("cancelRequested"), cancelRequested);
            acquisition.insert(QStringLiteral("stageMosaic"),
                               stageMosaicStatusToJson(m_scopeonecore->stageMosaicStatus()));
            acquisition.insert(QStringLiteral("skill"),
                               skillStatusToJson(m_scopeonecore->skillStatus()));
            acquisition.insert(QStringLiteral("progress"),
                               recordingProgressToJson(m_scopeonecore->recordingProgress()));
            acquisition.insert(QStringLiteral("writer"),
                               recordingWriterStatusToJson(m_scopeonecore->recordingWriterStatus()));

            QJsonArray experiments;
            QStringList experimentIds = m_scopeonecore->experimentIds();
            experimentIds.sort();
            for (const QString& experimentId : experimentIds)
            {
                scopeone::core::ExperimentDocument document;
                if (!m_scopeonecore->experimentDocument(experimentId, document))
                {
                    continue;
                }
                QJsonObject experiment;
                experiment.insert(QStringLiteral("experimentId"), experimentId);
                experiment.insert(QStringLiteral("state"),
                                  scopeone::core::experimentRunStateName(document.runState));
                experiment.insert(QStringLiteral("active"), experimentId == activeExperimentId);
                experiment.insert(QStringLiteral("cancelRequested"),
                                  experimentId == activeExperimentId && cancelRequested);
                experiments.append(experiment);
            }

            QJsonArray sessions;
            QStringList sessionIds = m_scopeonecore->recordingSessionIds();
            sessionIds.sort();
            for (const QString& sessionId : sessionIds)
            {
                const auto session = m_scopeonecore->recordingSession(sessionId);
                if (!session)
                {
                    continue;
                }
                QJsonObject frameCounts;
                for (const QString& cameraId : session->recordedCameraIds())
                {
                    frameCounts.insert(cameraId, session->recordedFrameCount(cameraId));
                }
                QJsonObject sessionState;
                sessionState.insert(QStringLiteral("sessionId"), sessionId);
                sessionState.insert(QStringLiteral("cameraIds"),
                                    QJsonArray::fromStringList(session->recordedCameraIds()));
                sessionState.insert(QStringLiteral("frameCount"), session->recordedFrameCount());
                sessionState.insert(QStringLiteral("frameCounts"), frameCounts);
                sessionState.insert(QStringLiteral("saved"), session->isSaved());
                sessions.append(sessionState);
            }

            QJsonObject snapshot;
            snapshot.insert(QStringLiteral("timestampMs"),
                            static_cast<double>(QDateTime::currentMSecsSinceEpoch()));
            snapshot.insert(QStringLiteral("application"), application);
            snapshot.insert(QStringLiteral("configuration"), configuration);
            snapshot.insert(QStringLiteral("hardware"), hardware);
            snapshot.insert(QStringLiteral("preview"), preview);
            snapshot.insert(QStringLiteral("processing"), processingStateToJson(m_scopeonecore));
            snapshot.insert(QStringLiteral("triggers"), triggersToJson(m_scopeonecore->triggers()));
            snapshot.insert(QStringLiteral("hooks"), hooksToJson(m_scopeonecore));
            snapshot.insert(QStringLiteral("scene"), scene);
            snapshot.insert(QStringLiteral("acquisition"), acquisition);
            snapshot.insert(QStringLiteral("experiments"), experiments);
            snapshot.insert(QStringLiteral("sessions"), sessions);

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("snapshot"), snapshot);
            return response;
        }

        if (type == QStringLiteral("frame_mapping_info"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("mappingName"), frameMemory(socket)->name());
            response.insert(QStringLiteral("mappingSize"), kFrameMappingSize);
            response.insert(QStringLiteral("headerBytes"), scopeone::core::kSharedFrameHeaderSize);
            response.insert(QStringLiteral("maxPayloadBytes"), scopeone::core::kSharedFrameMaxBytes);
            response.insert(QStringLiteral("pixelFormats"),
                            QJsonArray::fromStringList(QStringList{
                                QStringLiteral("Mono8"),
                                QStringLiteral("Mono16"),
                            }));
            return response;
        }

        if (type == QStringLiteral("camera_ids"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("cameraIds"), QJsonArray::fromStringList(m_scopeonecore->cameraIds()));
            return response;
        }

        if (type == QStringLiteral("loaded_devices"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("devices"), QJsonArray::fromStringList(m_scopeonecore->loadedDevices()));
            return response;
        }

        if (type == QStringLiteral("start_preview"))
        {
            const QString camera = request.value(QStringLiteral("camera")).toString(QStringLiteral("All"));
            const bool ok = m_scopeonecore->startPreview(camera);
            return ok ? makeResponse(type, true) : errorResponse(type, QStringLiteral("Failed to start preview"));
        }

        if (type == QStringLiteral("stop_preview"))
        {
            const QString camera = request.value(QStringLiteral("camera")).toString(QStringLiteral("All"));
            QString error;
            const bool ok = m_scopeonecore->stopPreview(camera, &error);
            return ok ? makeResponse(type, true)
                      : errorResponse(type, error.isEmpty() ? QStringLiteral("Failed to stop preview") : error);
        }

        if (type == QStringLiteral("image_windows"))
        {
            ImageWorkspace* workspace = m_scopeonecore->imageWorkspace();
            QJsonArray documents;
            for (const ImageDocumentInfo& document : workspace->documents())
            {
                documents.append(imageDocumentToJson(document));
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("activeDocumentId"), workspace->activeDocumentId());
            response.insert(QStringLiteral("documents"), documents);
            return response;
        }

        if (type == QStringLiteral("activate_image_window"))
        {
            const QString documentId = request.value(QStringLiteral("documentId")).toString();
            ImageWorkspace* workspace = m_scopeonecore->imageWorkspace();
            if (!workspace->activateDocument(documentId))
            {
                return errorResponse(type, QStringLiteral("Unknown image window"));
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("document"), imageDocumentToJson(workspace->document(documentId)));
            return response;
        }

        if (type == QStringLiteral("close_image_window"))
        {
            const bool ok = m_scopeonecore->imageWorkspace()->closeDocument(
                request.value(QStringLiteral("documentId")).toString());
            return ok ? makeResponse(type, true) : errorResponse(type, QStringLiteral("Unknown image window"));
        }

        if (type == QStringLiteral("list_layers"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("activeDocumentId"),
                            m_scopeonecore->imageWorkspace()->activeDocumentId());
            response.insert(QStringLiteral("layers"), layersToJson(m_scopeonecore, m_sceneModel));
            return response;
        }

        if (type == QStringLiteral("get_layer_histogram"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            scopeone::core::ScopeOneCore::HistogramStats stats;
            QJsonObject response = makeResponse(
                type,
                !layerKey.isEmpty() && m_scopeonecore->getLayerHistogram(layerKey, stats));
            if (!response.value(QStringLiteral("ok")).toBool())
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Layer has no current frame"));
                return response;
            }
            response.insert(QStringLiteral("layerKey"), layerKey);
            response.insert(QStringLiteral("histogram"), histogramToJson(stats));
            return response;
        }

        if (type == QStringLiteral("get_pixel_value"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            int x = 0;
            int y = 0;
            int value = 0;
            if (layerKey.isEmpty()
                || !intField(request, QStringLiteral("x"), x)
                || !intField(request, QStringLiteral("y"), y)
                || !m_scopeonecore->graphPixelValue(layerKey, QPoint(x, y), value))
            {
                return errorResponse(type,
                                QStringLiteral("Layer has no current frame or position is outside the image"));
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layerKey"), layerKey);
            response.insert(QStringLiteral("x"), x);
            response.insert(QStringLiteral("y"), y);
            response.insert(QStringLiteral("value"), value);
            return response;
        }

        if (type == QStringLiteral("auto_layer_levels")
            || type == QStringLiteral("full_layer_levels"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            scopeone::core::DocumentLayer layer;
            if (layerKey.isEmpty() || !m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown layerKey"));
            }
            const bool ok = type == QStringLiteral("auto_layer_levels")
                                ? m_scopeonecore->autoLayerLevels(layerKey)
                                : m_scopeonecore->fullLayerLevels(layerKey);
            if (!ok)
            {
                return errorResponse(type, QStringLiteral("Layer has no current frame"));
            }
            m_sceneModel->findLayer(layerKey, layer);
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layerKey"), layerKey);
            insertLayerDisplayFields(
                response, layer, m_sceneModel->layerAutoStretchEnabled(layerKey));
            return response;
        }

        if (type == QStringLiteral("set_layer_auto_stretch"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            const QJsonValue enabledValue = request.value(QStringLiteral("enabled"));
            scopeone::core::DocumentLayer layer;
            if (layerKey.isEmpty() || !m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown layerKey"));
            }
            if (!enabledValue.isBool())
            {
                return errorResponse(type, QStringLiteral("Missing enabled value"));
            }
            m_scopeonecore->setLayerAutoStretchEnabled(layerKey, enabledValue.toBool());
            m_sceneModel->findLayer(layerKey, layer);
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layerKey"), layerKey);
            insertLayerDisplayFields(
                response, layer, m_sceneModel->layerAutoStretchEnabled(layerKey));
            return response;
        }

        if (type == QStringLiteral("get_line_profile"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            int x1 = 0;
            int y1 = 0;
            int x2 = 0;
            int y2 = 0;
            if (layerKey.isEmpty()
                || !intField(request, QStringLiteral("x1"), x1)
                || !intField(request, QStringLiteral("y1"), y1)
                || !intField(request, QStringLiteral("x2"), x2)
                || !intField(request, QStringLiteral("y2"), y2)
                || QPoint(x1, y1) == QPoint(x2, y2))
            {
                return errorResponse(type, QStringLiteral("Missing or invalid line geometry"));
            }

            QVector<int> values;
            if (!m_scopeonecore->getLineProfile(layerKey,
                                                QPoint(x1, y1),
                                                QPoint(x2, y2),
                                                values))
            {
                return errorResponse(type,
                                QStringLiteral("Layer has no current frame or line is outside the image"));
            }
            QJsonArray samples;
            for (const int value : values)
            {
                samples.append(value);
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layerKey"), layerKey);
            response.insert(QStringLiteral("values"), samples);
            return response;
        }

        if (type == QStringLiteral("layer_options"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layouts"),
                            QJsonArray::fromStringList(QStringList{
                                QStringLiteral("side_by_side"),
                                QStringLiteral("overlay"),
                            }));
            response.insert(QStringLiteral("colormaps"),
                            QJsonArray::fromStringList(ImageSceneModel::supportedColormaps()));
            response.insert(QStringLiteral("blendingModes"),
                            QJsonArray::fromStringList(ImageSceneModel::supportedBlendingModes()));
            return response;
        }

        if (type == QStringLiteral("set_visible_layers"))
        {
            if (!request.value(QStringLiteral("layerKeys")).isArray())
            {
                return errorResponse(type, QStringLiteral("Missing layerKeys"));
            }

            const QStringList layerKeys = stringArrayFromJson(request.value(QStringLiteral("layerKeys")).toArray());
            for (const QString& layerKey : layerKeys)
            {
                scopeone::core::DocumentLayer layer;
                if (!m_sceneModel->findLayer(layerKey, layer))
                {
                    return errorResponse(type, QStringLiteral("Unknown layerKey: %1").arg(layerKey));
                }
            }

            m_sceneModel->setVisibleLayers(layerKeys);
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("visibleLayers"),
                            QJsonArray::fromStringList(m_sceneModel->visibleLayerIds()));
            return response;
        }

        if (type == QStringLiteral("set_layer_layout"))
        {
            ImageSceneModel::LayerLayout layout = ImageSceneModel::LayerLayout::SideBySide;
            if (!ImageSceneModel::layerLayoutFromName(request.value(QStringLiteral("layout")).toString(), layout))
            {
                return errorResponse(type, QStringLiteral("Unknown layer layout"));
            }
            m_sceneModel->setLayerLayout(layout);
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layout"), ImageSceneModel::layerLayoutName(m_sceneModel->layerLayout()));
            return response;
        }

        if (type == QStringLiteral("remove_static_layer"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            scopeone::core::DocumentLayer layer;
            if (!m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown static layerKey"));
            }
            if (layer.kind == DocumentLayerKind::Gallery)
            {
                return errorResponse(type, QStringLiteral("This layer belongs to an image window, close it with close_image_window"));
            }
            if (layer.kind != DocumentLayerKind::Static)
            {
                return errorResponse(type, QStringLiteral("Missing or unknown static layerKey"));
            }
            m_scopeonecore->removeStaticFrame(layer.sourceId);
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("clear_static_layers"))
        {
            m_scopeonecore->clearStaticFrames();
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("get_source_display_transform"))
        {
            const QString sourceId = request.value(QStringLiteral("sourceId")).toString().trimmed();
            QJsonObject response = makeResponse(type, m_sceneModel->hasSource(sourceId));
            if (!response.value(QStringLiteral("ok")).toBool())
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Missing or unknown sourceId"));
                return response;
            }
            const ImageSceneModel::SourceDisplayTransform transform =
                m_sceneModel->sourceDisplayTransform(sourceId);
            response.insert(QStringLiteral("sourceId"), sourceId);
            response.insert(QStringLiteral("offsetX"), transform.offsetX);
            response.insert(QStringLiteral("offsetY"), transform.offsetY);
            response.insert(QStringLiteral("zoomPercent"), transform.zoomPercent);
            response.insert(QStringLiteral("flipX"), transform.flipX);
            response.insert(QStringLiteral("flipY"), transform.flipY);
            return response;
        }

        if (type == QStringLiteral("set_source_display_transform"))
        {
            const QString sourceId = request.value(QStringLiteral("sourceId")).toString().trimmed();
            if (!m_sceneModel->hasSource(sourceId))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown sourceId"));
            }
            ImageSceneModel::SourceDisplayTransform transform =
                m_sceneModel->sourceDisplayTransform(sourceId);
            if ((request.contains(QStringLiteral("offsetX"))
                 && !intField(request, QStringLiteral("offsetX"), transform.offsetX))
                || (request.contains(QStringLiteral("offsetY"))
                    && !intField(request, QStringLiteral("offsetY"), transform.offsetY))
                || (request.contains(QStringLiteral("zoomPercent"))
                    && !intField(request, QStringLiteral("zoomPercent"), transform.zoomPercent)))
            {
                return errorResponse(type,
                                QStringLiteral("Display transform values must be integers"));
            }
            const QStringList booleanFields{QStringLiteral("flipX"), QStringLiteral("flipY")};
            for (const QString& field : booleanFields)
            {
                if (request.contains(field) && !request.value(field).isBool())
                {
                    return errorResponse(type, QStringLiteral("%1 must be a boolean").arg(field));
                }
            }

            transform.flipX = request.value(QStringLiteral("flipX")).toBool(transform.flipX);
            transform.flipY = request.value(QStringLiteral("flipY")).toBool(transform.flipY);
            m_sceneModel->setSourceDisplayTransform(sourceId, transform);
            transform = m_sceneModel->sourceDisplayTransform(sourceId);

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("sourceId"), sourceId);
            response.insert(QStringLiteral("offsetX"), transform.offsetX);
            response.insert(QStringLiteral("offsetY"), transform.offsetY);
            response.insert(QStringLiteral("zoomPercent"), transform.zoomPercent);
            response.insert(QStringLiteral("flipX"), transform.flipX);
            response.insert(QStringLiteral("flipY"), transform.flipY);
            return response;
        }

        if (type == QStringLiteral("reset_source_display_transform"))
        {
            const QString sourceId = request.value(QStringLiteral("sourceId")).toString().trimmed();
            if (!m_sceneModel->resetSourceDisplayTransform(sourceId))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown sourceId"));
            }
            const ImageSceneModel::SourceDisplayTransform transform =
                m_sceneModel->sourceDisplayTransform(sourceId);
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("sourceId"), sourceId);
            response.insert(QStringLiteral("offsetX"), transform.offsetX);
            response.insert(QStringLiteral("offsetY"), transform.offsetY);
            response.insert(QStringLiteral("zoomPercent"), transform.zoomPercent);
            response.insert(QStringLiteral("flipX"), transform.flipX);
            response.insert(QStringLiteral("flipY"), transform.flipY);
            return response;
        }

        if (type == QStringLiteral("set_layer_display"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            scopeone::core::DocumentLayer layer;
            if (layerKey.isEmpty() || !m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown layerKey"));
            }

            const bool hasColormap = request.contains(QStringLiteral("colormap"));
            const QString colormap = request.value(QStringLiteral("colormap")).toString().trimmed();
            const bool hasBlending = request.contains(QStringLiteral("blending"));
            const QString blending = request.value(QStringLiteral("blending")).toString().trimmed();
            const bool hasLevels = request.contains(QStringLiteral("minLevel"))
                                   || request.contains(QStringLiteral("maxLevel"))
                                   || request.contains(QStringLiteral("maxPossible"));
            int minLevel = 0;
            int maxLevel = 0;
            int maxPossible = 0;
            int opacityPercent = 100;
            const QJsonValue visibleValue = request.value(QStringLiteral("visible"));
            const QJsonValue gammaValue = request.value(QStringLiteral("gamma"));

            if ((request.contains(QStringLiteral("visible")) && !visibleValue.isBool())
                || (request.contains(QStringLiteral("opacityPercent"))
                    && !intField(request, QStringLiteral("opacityPercent"), opacityPercent))
                || (request.contains(QStringLiteral("gamma"))
                    && (!gammaValue.isDouble() || !std::isfinite(gammaValue.toDouble()))))
            {
                return errorResponse(type, QStringLiteral("Invalid layer display value"));
            }

            if (hasColormap)
            {
                if (!ImageSceneModel::supportedColormaps().contains(colormap, Qt::CaseInsensitive))
                {
                    return errorResponse(type, QStringLiteral("Unsupported colormap"));
                }
            }
            if (hasBlending)
            {
                if (!ImageSceneModel::supportedBlendingModes().contains(blending, Qt::CaseInsensitive))
                {
                    return errorResponse(type, QStringLiteral("Unsupported blending mode"));
                }
            }
            if (hasLevels)
            {
                if (!intField(request, QStringLiteral("minLevel"), minLevel)
                    || !intField(request, QStringLiteral("maxLevel"), maxLevel)
                    || !intField(request, QStringLiteral("maxPossible"), maxPossible))
                {
                    return errorResponse(type, QStringLiteral("Display levels require minLevel, maxLevel, and maxPossible"));
                }
            }

            if (request.contains(QStringLiteral("visible")))
            {
                m_sceneModel->setLayerVisible(layerKey, visibleValue.toBool());
            }
            if (request.contains(QStringLiteral("opacityPercent")))
            {
                m_sceneModel->setLayerOpacityPercent(layerKey, opacityPercent);
            }
            if (request.contains(QStringLiteral("gamma")))
            {
                m_sceneModel->setLayerGamma(layerKey, gammaValue.toDouble());
            }
            if (hasColormap)
            {
                m_sceneModel->setLayerColormap(layerKey, colormap);
            }
            if (hasBlending)
            {
                m_sceneModel->setLayerBlending(layerKey, blending);
            }
            if (hasLevels)
            {
                m_scopeonecore->setLayerAutoStretchEnabled(layerKey, false);
                m_sceneModel->setLayerDisplayLevels(layerKey, minLevel, maxLevel, maxPossible);
            }

            m_sceneModel->findLayer(layerKey, layer);
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layerKey"), layerKey);
            insertLayerDisplayFields(
                response, layer, m_sceneModel->layerAutoStretchEnabled(layerKey));
            return response;
        }

        if (type == QStringLiteral("move_layer"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            const int offset = request.value(QStringLiteral("offset")).toInt(0);
            scopeone::core::DocumentLayer layer;
            if (layerKey.isEmpty() || !m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown layerKey"));
            }

            const bool moved = m_sceneModel->moveLayer(layerKey, offset);
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("moved"), moved);
            response.insert(QStringLiteral("layers"),
                            QJsonArray::fromStringList(m_sceneModel->layerIds()));
            return response;
        }

        if (type == QStringLiteral("config_groups"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("groups"),
                            QJsonArray::fromStringList(m_scopeonecore->availableConfigGroups()));
            response.insert(QStringLiteral("channelGroup"), m_scopeonecore->channelGroup());
            return response;
        }

        if (type == QStringLiteral("configs"))
        {
            const QString group = request.value(QStringLiteral("group")).toString().trimmed();
            QJsonObject response = makeResponse(type, !group.isEmpty());
            if (group.isEmpty())
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Missing group"));
                return response;
            }
            response.insert(QStringLiteral("configs"),
                            QJsonArray::fromStringList(m_scopeonecore->availableConfigs(group)));
            return response;
        }

        if (type == QStringLiteral("current_config"))
        {
            const QString group = request.value(QStringLiteral("group")).toString().trimmed();
            QJsonObject response = makeResponse(type, !group.isEmpty());
            if (group.isEmpty())
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Missing group"));
                return response;
            }
            response.insert(QStringLiteral("config"), m_scopeonecore->currentConfig(group));
            return response;
        }

        if (type == QStringLiteral("set_config"))
        {
            const QString group = request.value(QStringLiteral("group")).toString().trimmed();
            const QString config = request.value(QStringLiteral("config")).toString().trimmed();
            if (group.isEmpty() || config.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing group or config"));
            }
            QString errorMessage;
            if (!m_scopeonecore->setConfig(group, config, &errorMessage))
            {
                return errorResponse(type, errorMessage);
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("config"), m_scopeonecore->currentConfig(group));
            return response;
        }

        if (type == QStringLiteral("config_preset"))
        {
            const QString group = request.value(QStringLiteral("group")).toString().trimmed();
            const QString preset = request.value(QStringLiteral("preset")).toString().trimmed();
            if (!m_scopeonecore->availableConfigs(group).contains(preset))
                return errorResponse(type, QStringLiteral("Unknown group or preset"));
            QJsonArray settings;
            for (const auto& setting : m_scopeonecore->configPresetSettings(group, preset))
            {
                settings.append(QJsonObject{{QStringLiteral("device"), setting.device},
                                            {QStringLiteral("property"), setting.property},
                                            {QStringLiteral("value"), setting.value}});
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("settings"), settings);
            return response;
        }

        if (type == QStringLiteral("set_config_preset") || type == QStringLiteral("remove_config_preset")
            || type == QStringLiteral("rename_config_preset") || type == QStringLiteral("add_config_group")
            || type == QStringLiteral("remove_config_group") || type == QStringLiteral("rename_config_group")
            || type == QStringLiteral("set_config_group_properties"))
        {
            const QString group = request.value(QStringLiteral("group")).toString().trimmed();
            const QString preset = request.value(QStringLiteral("preset")).toString().trimmed();
            const QString newName = request.value(QStringLiteral("newName")).toString().trimmed();
            const bool presetRequest = type.endsWith(QStringLiteral("_config_preset"));
            if (group.isEmpty() || (presetRequest && preset.isEmpty()))
                return errorResponse(type, presetRequest ? QStringLiteral("Missing group or preset")
                                                         : QStringLiteral("Missing group"));
            if (type.startsWith(QStringLiteral("rename_")) && newName.isEmpty())
                return errorResponse(type, QStringLiteral("Missing newName"));
            // set_config_preset takes settings, add_config_group and set_config_group_properties properties
            const QString listField = type == QStringLiteral("set_config_preset") ? QStringLiteral("settings")
                                                                                 : QStringLiteral("properties");
            QList<scopeone::core::ConfigSetting> settings;
            if (type == QStringLiteral("set_config_preset") || type == QStringLiteral("add_config_group")
                || type == QStringLiteral("set_config_group_properties"))
            {
                const QJsonValue values = request.value(listField);
                if (!values.isArray()) return errorResponse(type, QStringLiteral("Missing %1 array").arg(listField));
                for (const auto& value : values.toArray())
                {
                    const QJsonObject item = value.toObject();
                    settings.append({item.value(QStringLiteral("device")).toString(),
                                     item.value(QStringLiteral("property")).toString(),
                                     item.value(QStringLiteral("value")).toString()});
                }
            }
            QString errorMessage;
            bool ok = false;
            if (type == QStringLiteral("set_config_preset"))
                ok = m_scopeonecore->setConfigPreset(group, preset, settings, &errorMessage);
            else if (type == QStringLiteral("remove_config_preset"))
                ok = m_scopeonecore->removeConfigPreset(group, preset, &errorMessage);
            else if (type == QStringLiteral("rename_config_preset"))
                ok = m_scopeonecore->renameConfigPreset(group, preset, newName, &errorMessage);
            else if (type == QStringLiteral("add_config_group"))
                ok = m_scopeonecore->createConfigGroup(group, settings, &errorMessage);
            else if (type == QStringLiteral("remove_config_group"))
                ok = m_scopeonecore->removeConfigGroup(group, &errorMessage);
            else if (type == QStringLiteral("rename_config_group"))
                ok = m_scopeonecore->renameConfigGroup(group, newName, &errorMessage);
            else
                ok = m_scopeonecore->setConfigGroupProperties(group, settings, &errorMessage);
            if (!ok) return errorResponse(type, errorMessage);
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("triggers"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("triggers"), triggersToJson(m_scopeonecore->triggers()));
            return response;
        }

        if (type == QStringLiteral("set_triggers"))
        {
            QList<scopeone::core::ScopeOneCore::Trigger> triggers;
            QString errorMessage;
            if (!triggersFromJson(request.value(QStringLiteral("triggers")), triggers, errorMessage)
                || !m_scopeonecore->setTriggers(triggers, &errorMessage))
            {
                return errorResponse(type, errorMessage);
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("triggers"), triggersToJson(m_scopeonecore->triggers()));
            return response;
        }

        if (type == QStringLiteral("light_sources"))
        {
            QJsonArray sources;
            for (const auto& source : m_scopeonecore->lightSources())
            {
                QJsonObject item;
                item.insert(QStringLiteral("name"), source.name);
                item.insert(QStringLiteral("enableDevice"), source.enableDevice);
                item.insert(QStringLiteral("enableProperty"), source.enableProperty);
                item.insert(QStringLiteral("onValue"), source.onValue);
                item.insert(QStringLiteral("offValue"), source.offValue);
                item.insert(QStringLiteral("powerDevice"), source.powerDevice);
                item.insert(QStringLiteral("powerProperty"), source.powerProperty);
                item.insert(QStringLiteral("readingDevice"), source.readingDevice);
                item.insert(QStringLiteral("readingProperty"), source.readingProperty);
                sources.append(item);
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("sources"), sources);
            return response;
        }

        if (type == QStringLiteral("set_light_source"))
        {
            scopeone::core::ScopeOneCore::LightSource source;
            source.name = request.value(QStringLiteral("name")).toString();
            source.enableDevice = request.value(QStringLiteral("enableDevice")).toString();
            source.enableProperty = request.value(QStringLiteral("enableProperty")).toString();
            source.onValue = request.value(QStringLiteral("onValue")).toString();
            source.offValue = request.value(QStringLiteral("offValue")).toString();
            source.powerDevice = request.value(QStringLiteral("powerDevice")).toString();
            source.powerProperty = request.value(QStringLiteral("powerProperty")).toString();
            source.readingDevice = request.value(QStringLiteral("readingDevice")).toString();
            source.readingProperty = request.value(QStringLiteral("readingProperty")).toString();
            QString errorMessage;
            if (!m_scopeonecore->setLightSource(source, &errorMessage)) return errorResponse(type, errorMessage);
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("create_line_markup"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            scopeone::core::DocumentLayer layer;
            if (layerKey.isEmpty() || !m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown layerKey"));
            }

            int x1 = 0;
            int y1 = 0;
            int x2 = 0;
            int y2 = 0;
            if (!intField(request, QStringLiteral("x1"), x1)
                || !intField(request, QStringLiteral("y1"), y1)
                || !intField(request, QStringLiteral("x2"), x2)
                || !intField(request, QStringLiteral("y2"), y2))
            {
                return errorResponse(type, QStringLiteral("Missing markup geometry"));
            }

            const ImageSceneModel::MarkupRole role = markupRoleFromJson(request.value(QStringLiteral("role")));
            if (role == ImageSceneModel::MarkupRole::Roi)
            {
                return errorResponse(type, QStringLiteral("Invalid markup role for line"));
            }

            const QPoint start(x1, y1);
            const QPoint end(x2, y2);
            if (start == end)
            {
                return errorResponse(type, QStringLiteral("Invalid markup geometry"));
            }

            const QString id = m_sceneModel->createLine(
                layerKey,
                start,
                end,
                request.value(QStringLiteral("label")).toString(),
                role);
            if (id.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Invalid markup geometry or layer"));
            }

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("markupId"), id);
            return response;
        }

        if (type == QStringLiteral("create_rect_markup"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            scopeone::core::DocumentLayer layer;
            if (layerKey.isEmpty() || !m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown layerKey"));
            }

            int x = 0;
            int y = 0;
            int width = 0;
            int height = 0;
            if (!intField(request, QStringLiteral("x"), x)
                || !intField(request, QStringLiteral("y"), y)
                || !intField(request, QStringLiteral("width"), width)
                || !intField(request, QStringLiteral("height"), height))
            {
                return errorResponse(type, QStringLiteral("Missing markup geometry"));
            }
            if (width <= 0 || height <= 0)
            {
                return errorResponse(type, QStringLiteral("Invalid markup geometry"));
            }

            const ImageSceneModel::MarkupRole role = markupRoleFromJson(request.value(QStringLiteral("role")));
            if (role == ImageSceneModel::MarkupRole::CrossSection)
            {
                return errorResponse(type, QStringLiteral("Invalid markup role for rect"));
            }

            const QString id = m_sceneModel->createRect(
                layerKey,
                QRect(x, y, width, height),
                request.value(QStringLiteral("label")).toString(),
                role);
            if (id.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Invalid markup geometry or layer"));
            }

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("markupId"), id);
            return response;
        }

        if (type == QStringLiteral("list_markups"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            scopeone::core::DocumentLayer layer;
            if (!layerKey.isEmpty() && !m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown layerKey"));
            }

            QJsonArray markups;
            for (const ImageSceneModel::Markup& markup : m_sceneModel->markups(layerKey))
            {
                markups.append(markupToJson(markup));
            }

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("markups"), markups);
            return response;
        }

        if (type == QStringLiteral("update_markup"))
        {
            const QString markupId = request.value(QStringLiteral("markupId")).toString().trimmed();
            ImageSceneModel::Markup markup;
            if (markupId.isEmpty() || !m_sceneModel->findMarkup(markupId, markup))
            {
                return errorResponse(type, QStringLiteral("Unknown markup"));
            }

            if (request.contains(QStringLiteral("label"))
                && !m_sceneModel->setLabel(markupId, request.value(QStringLiteral("label")).toString()))
            {
                return errorResponse(type, QStringLiteral("Failed to update markup label"));
            }
            if (request.contains(QStringLiteral("visible"))
                && !m_sceneModel->setVisible(markupId, request.value(QStringLiteral("visible")).toBool(true)))
            {
                return errorResponse(type, QStringLiteral("Failed to update markup visibility"));
            }
            if (request.contains(QStringLiteral("selected")))
            {
                const bool selected = request.value(QStringLiteral("selected")).toBool(false);
                if (selected)
                {
                    if (!m_sceneModel->selectOnly(markupId))
                    {
                        return errorResponse(type, QStringLiteral("Failed to select markup"));
                    }
                }
                else if (!m_sceneModel->setSelected(markupId, false))
                {
                    return errorResponse(type, QStringLiteral("Failed to update markup selection"));
                }
            }

            const bool hasLineGeometry = request.contains(QStringLiteral("x1"))
                || request.contains(QStringLiteral("y1"))
                || request.contains(QStringLiteral("x2"))
                || request.contains(QStringLiteral("y2"));
            const bool hasRectGeometry = request.contains(QStringLiteral("x"))
                || request.contains(QStringLiteral("y"))
                || request.contains(QStringLiteral("width"))
                || request.contains(QStringLiteral("height"));
            if ((markup.type == ImageSceneModel::MarkupType::Line && hasRectGeometry)
                || (markup.type == ImageSceneModel::MarkupType::Rect && hasLineGeometry))
            {
                return errorResponse(type, QStringLiteral("Invalid markup geometry for type"));
            }

            if (markup.type == ImageSceneModel::MarkupType::Line && hasLineGeometry)
            {
                int x1 = markup.start.x();
                int y1 = markup.start.y();
                int x2 = markup.end.x();
                int y2 = markup.end.y();
                if ((request.contains(QStringLiteral("x1")) && !intField(request, QStringLiteral("x1"), x1))
                    || (request.contains(QStringLiteral("y1")) && !intField(request, QStringLiteral("y1"), y1))
                    || (request.contains(QStringLiteral("x2")) && !intField(request, QStringLiteral("x2"), x2))
                    || (request.contains(QStringLiteral("y2")) && !intField(request, QStringLiteral("y2"), y2))
                    || !m_sceneModel->updateLine(markupId, QPoint(x1, y1), QPoint(x2, y2)))
                {
                    return errorResponse(type, QStringLiteral("Invalid line markup geometry"));
                }
            }

            if (markup.type == ImageSceneModel::MarkupType::Rect && hasRectGeometry)
            {
                int x = markup.rect.x();
                int y = markup.rect.y();
                int width = markup.rect.width();
                int height = markup.rect.height();
                if ((request.contains(QStringLiteral("x")) && !intField(request, QStringLiteral("x"), x))
                    || (request.contains(QStringLiteral("y")) && !intField(request, QStringLiteral("y"), y))
                    || (request.contains(QStringLiteral("width")) && !intField(request, QStringLiteral("width"), width))
                    || (request.contains(QStringLiteral("height")) && !intField(request, QStringLiteral("height"), height))
                    || !m_sceneModel->updateRect(markupId, QRect(x, y, width, height)))
                {
                    return errorResponse(type, QStringLiteral("Invalid rect markup geometry"));
                }
            }

            if (!m_sceneModel->findMarkup(markupId, markup))
            {
                return errorResponse(type, QStringLiteral("Unknown markup"));
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("markup"), markupToJson(markup));
            return response;
        }

        if (type == QStringLiteral("remove_markup"))
        {
            const QString markupId = request.value(QStringLiteral("markupId")).toString().trimmed();
            if (markupId.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing markupId"));
            }
            if (!m_sceneModel->remove(markupId))
            {
                return errorResponse(type, QStringLiteral("Unknown markup"));
            }
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("clear_markups"))
        {
            const QString layerKey = request.value(QStringLiteral("layerKey")).toString().trimmed();
            scopeone::core::DocumentLayer layer;
            if (!layerKey.isEmpty() && !m_sceneModel->findLayer(layerKey, layer))
            {
                return errorResponse(type, QStringLiteral("Missing or unknown layerKey"));
            }

            m_sceneModel->clear(layerKey);
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("device_properties"))
        {
            const QString device = request.value(QStringLiteral("device")).toString().trimmed();
            const bool fromCache = request.value(QStringLiteral("fromCache")).toBool(true);
            QJsonObject response = makeResponse(type, !device.isEmpty());
            if (device.isEmpty())
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Missing device"));
                return response;
            }

            QJsonArray properties;
            for (const auto& info : m_scopeonecore->deviceProperties(device, fromCache))
            {
                properties.append(propertyInfoToJson(info));
            }
            response.insert(QStringLiteral("properties"), properties);
            return response;
        }

        if (type == QStringLiteral("device_property_names"))
        {
            const QString device = request.value(QStringLiteral("device")).toString().trimmed();
            QJsonObject response = makeResponse(type, !device.isEmpty());
            if (device.isEmpty())
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Missing device"));
                return response;
            }
            response.insert(QStringLiteral("names"),
                            QJsonArray::fromStringList(m_scopeonecore->devicePropertyNames(device)));
            return response;
        }

        if (type == QStringLiteral("get_property"))
        {
            const QString device = request.value(QStringLiteral("device")).toString().trimmed();
            const QString property = request.value(QStringLiteral("property")).toString().trimmed();
            const bool fromCache = request.value(QStringLiteral("fromCache")).toBool(true);
            QJsonObject response = makeResponse(type, !device.isEmpty() && !property.isEmpty());
            if (device.isEmpty() || property.isEmpty())
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Missing device or property"));
                return response;
            }
            response.insert(QStringLiteral("value"), m_scopeonecore->getPropertyValue(device, property, fromCache));
            return response;
        }

        if (type == QStringLiteral("set_property"))
        {
            QString errorMessage;
            const QString device = request.value(QStringLiteral("device")).toString().trimmed();
            const QString property = request.value(QStringLiteral("property")).toString().trimmed();
            const QString value = request.value(QStringLiteral("value")).toString();
            const bool ok = !device.isEmpty()
                && !property.isEmpty()
                && m_scopeonecore->setPropertyValue(device, property, value, &errorMessage);
            return ok ? makeResponse(type, true) : errorResponse(type,
                                errorMessage.isEmpty()
                                    ? QStringLiteral("Failed to set property")
                                    : errorMessage);
        }

        if (type == QStringLiteral("read_exposure"))
        {
            const QString camera = request.value(QStringLiteral("camera")).toString(QStringLiteral("All"));
            // All failed as soon as the cameras had different exposures, so it answers each camera,
            // and exposureMs only when they agree
            if (camera.compare(QStringLiteral("All"), Qt::CaseInsensitive) == 0)
            {
                QJsonObject exposures;
                for (const QString& cameraId : m_scopeonecore->cameraIds())
                {
                    double exposureMs = 0.0;
                    if (!m_scopeonecore->readExposure(cameraId, exposureMs))
                    {
                        return errorResponse(type, QStringLiteral("Failed to read the exposure of %1").arg(cameraId));
                    }
                    exposures.insert(cameraId, exposureMs);
                }
                QJsonObject response = makeResponse(type, true);
                response.insert(QStringLiteral("cameras"), exposures);
                double exposureMs = 0.0;
                if (m_scopeonecore->readExposure(camera, exposureMs))
                {
                    response.insert(QStringLiteral("exposureMs"), exposureMs);
                }
                return response;
            }
            double exposureMs = 0.0;
            QJsonObject response = makeResponse(type, m_scopeonecore->readExposure(camera, exposureMs));
            if (response.value(QStringLiteral("ok")).toBool())
            {
                response.insert(QStringLiteral("exposureMs"), exposureMs);
            }
            else
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Failed to read exposure"));
            }
            return response;
        }

        if (type == QStringLiteral("camera_pixel_size") || type == QStringLiteral("set_camera_pixel_size"))
        {
            const QString camera = request.value(QStringLiteral("camera")).toString().trimmed();
            if (!m_scopeonecore->cameraIds().contains(camera))
                return errorResponse(type, QStringLiteral("Missing or unknown camera"));
            if (type == QStringLiteral("set_camera_pixel_size"))
            {
                std::optional<std::array<double, 4>> affine;
                if (request.contains(QStringLiteral("affine")))
                {
                    const QJsonArray values = request.value(QStringLiteral("affine")).toArray();
                    if (values.size() != 4)
                        return errorResponse(type, QStringLiteral("affine must be 4 numbers"));
                    affine = std::array<double, 4>{values.at(0).toDouble(), values.at(1).toDouble(),
                                                   values.at(2).toDouble(), values.at(3).toDouble()};
                }
                QString error;
                if (!m_scopeonecore->setCameraPixelSize(camera, request.value(QStringLiteral("pixelSizeUm")).toDouble(-1.0),
                                                        affine, request.value(QStringLiteral("group")).toString(),
                                                        request.value(QStringLiteral("preset")).toString(), &error))
                {
                    return errorResponse(type, error);
                }
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("pixelSizeUm"), m_scopeonecore->cameraPixelSizeUm(camera));
            response.insert(QStringLiteral("preset"), m_scopeonecore->cameraPixelSizePreset(camera));
            if (const auto affine = m_scopeonecore->cameraStageAffine(camera))
            {
                response.insert(QStringLiteral("affine"),
                                QJsonArray{(*affine)[0], (*affine)[1], (*affine)[2], (*affine)[3]});
            }
            return response;
        }

        if (type == QStringLiteral("set_exposure"))
        {
            const QString camera = request.value(QStringLiteral("camera")).toString(QStringLiteral("All"));
            const QJsonValue exposureValue = request.value(QStringLiteral("exposureMs"));
            if (!exposureValue.isDouble())
            {
                return errorResponse(type, QStringLiteral("Missing exposureMs"));
            }
            QString error;
            if (!m_scopeonecore->setExposure(camera, exposureValue.toDouble(), &error))
            {
                return errorResponse(type, error.isEmpty() ? QStringLiteral("Failed to set exposure") : error);
            }

            double exposureMs = 0.0;
            QJsonObject response = makeResponse(type, true);
            if (m_scopeonecore->readExposure(camera, exposureMs))
            {
                response.insert(QStringLiteral("exposureMs"), exposureMs);
            }
            return response;
        }

        if (type == QStringLiteral("get_roi"))
        {
            const QString camera = request.value(QStringLiteral("camera")).toString().trimmed();
            if (camera.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing camera"));
            }

            int x = 0;
            int y = 0;
            int width = 0;
            int height = 0;
            if (!m_scopeonecore->getROI(camera, x, y, width, height))
            {
                return errorResponse(type, QStringLiteral("Failed to read ROI"));
            }

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("x"), x);
            response.insert(QStringLiteral("y"), y);
            response.insert(QStringLiteral("width"), width);
            response.insert(QStringLiteral("height"), height);
            return response;
        }

        if (type == QStringLiteral("set_roi"))
        {
            const QString camera = request.value(QStringLiteral("camera")).toString().trimmed();
            if (camera.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing camera"));
            }

            int x = 0;
            int y = 0;
            int width = 0;
            int height = 0;
            if (!intField(request, QStringLiteral("x"), x)
                || !intField(request, QStringLiteral("y"), y)
                || !intField(request, QStringLiteral("width"), width)
                || !intField(request, QStringLiteral("height"), height)
                || width <= 0
                || height <= 0)
            {
                return errorResponse(type, QStringLiteral("Invalid ROI"));
            }
            if (!m_scopeonecore->setROI(camera, x, y, width, height))
            {
                return errorResponse(type, QStringLiteral("Failed to set ROI"));
            }

            QJsonObject response = makeResponse(type, true);
            if (m_scopeonecore->getROI(camera, x, y, width, height))
            {
                response.insert(QStringLiteral("readBack"), true);
            }
            else
            {
                response.insert(QStringLiteral("readBack"), false);
            }
            response.insert(QStringLiteral("x"), x);
            response.insert(QStringLiteral("y"), y);
            response.insert(QStringLiteral("width"), width);
            response.insert(QStringLiteral("height"), height);
            return response;
        }

        if (type == QStringLiteral("set_half_roi"))
        {
            const QString camera = request.value(QStringLiteral("camera")).toString().trimmed();
            if (camera.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing camera"));
            }
            if (!m_scopeonecore->setHalfROI(camera))
            {
                return errorResponse(type, QStringLiteral("Failed to set Half ROI"));
            }

            int x = 0;
            int y = 0;
            int width = 0;
            int height = 0;
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("readBack"),
                            m_scopeonecore->getROI(camera, x, y, width, height));
            response.insert(QStringLiteral("x"), x);
            response.insert(QStringLiteral("y"), y);
            response.insert(QStringLiteral("width"), width);
            response.insert(QStringLiteral("height"), height);
            return response;
        }

        if (type == QStringLiteral("clear_roi"))
        {
            const QString camera = request.value(QStringLiteral("camera"))
                                       .toString(QStringLiteral("All"))
                                       .trimmed();
            if (camera.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing camera"));
            }
            if (!m_scopeonecore->clearROI(camera))
            {
                return errorResponse(type, QStringLiteral("Failed to clear ROI"));
            }
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("xy_stage_devices"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("devices"), QJsonArray::fromStringList(m_scopeonecore->xyStageDevices()));
            return response;
        }

        if (type == QStringLiteral("z_stage_devices"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("devices"), QJsonArray::fromStringList(m_scopeonecore->zStageDevices()));
            return response;
        }

        if (type == QStringLiteral("current_xy_stage_device"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("device"), m_scopeonecore->currentXYStageDevice());
            return response;
        }

        if (type == QStringLiteral("current_focus_device"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("device"), m_scopeonecore->currentFocusDevice());
            return response;
        }

        if (type == QStringLiteral("read_xy_position"))
        {
            const QString device = stringValueOrDefault(request,
                                                        QStringLiteral("device"),
                                                        m_scopeonecore->currentXYStageDevice());
            double x = 0.0;
            double y = 0.0;
            const bool ok = m_scopeonecore->readXYPosition(device, x, y);
            QJsonObject response = makeResponse(type, ok);
            if (ok)
            {
                response.insert(QStringLiteral("x"), x);
                response.insert(QStringLiteral("y"), y);
            }
            else
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Failed to read XY position"));
            }
            return response;
        }

        if (type == QStringLiteral("read_z_position"))
        {
            const QString device = stringValueOrDefault(request,
                                                        QStringLiteral("device"),
                                                        m_scopeonecore->currentFocusDevice());
            double z = 0.0;
            const bool ok = m_scopeonecore->readZPosition(device, z);
            QJsonObject response = makeResponse(type, ok);
            if (ok)
            {
                response.insert(QStringLiteral("z"), z);
            }
            else
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Failed to read Z position"));
            }
            return response;
        }

        if (type == QStringLiteral("start_stage_mosaic"))
        {
            scopeone::core::ScopeOneCore::StageMosaicPlan plan;
            plan.cameraId = request.value(QStringLiteral("cameraId")).toString().trimmed();
            plan.xyStageId = request.value(QStringLiteral("xyStageId")).toString().trimmed();

            auto readOptionalInt = [&request](const QString& key, int& value)
            {
                return !request.contains(key) || intField(request, key, value);
            };
            auto readOptionalDouble = [&request](const QString& key, double& value)
            {
                if (!request.contains(key))
                {
                    return true;
                }
                const QJsonValue field = request.value(key);
                if (!field.isDouble() || !std::isfinite(field.toDouble()))
                {
                    return false;
                }
                value = field.toDouble();
                return true;
            };

            const QJsonValue returnToStartValue = request.value(QStringLiteral("returnToStart"));
            const QJsonValue gallerySaveDirValue = request.value(QStringLiteral("gallerySaveDir"));
            if (plan.cameraId.isEmpty()
                || plan.xyStageId.isEmpty()
                || !readOptionalInt(QStringLiteral("rows"), plan.rows)
                || !readOptionalInt(QStringLiteral("columns"), plan.columns)
                || !readOptionalDouble(QStringLiteral("stepXUm"), plan.stepXUm)
                || !readOptionalDouble(QStringLiteral("stepYUm"), plan.stepYUm)
                || !readOptionalInt(QStringLiteral("settleMs"), plan.settleMs)
                || (!returnToStartValue.isUndefined() && !returnToStartValue.isBool())
                || (!gallerySaveDirValue.isUndefined() && !gallerySaveDirValue.isString()))
            {
                return errorResponse(type, QStringLiteral("Invalid stage mosaic request"));
            }
            plan.returnToStart = returnToStartValue.toBool(true);
            plan.gallerySaveDir = gallerySaveDirValue.toString().trimmed();

            QString errorMessage;
            if (!m_scopeonecore->startStageMosaic(plan, &errorMessage))
            {
                return errorResponse(type, errorMessage);
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("status"),
                            stageMosaicStatusToJson(m_scopeonecore->stageMosaicStatus()));
            return response;
        }

        if (type == QStringLiteral("stage_mosaic_status"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("status"),
                            stageMosaicStatusToJson(m_scopeonecore->stageMosaicStatus()));
            return response;
        }

        if (type == QStringLiteral("cancel_stage_mosaic"))
        {
            if (!m_scopeonecore->isStageMosaicRunning())
            {
                return errorResponse(type, QStringLiteral("No stage mosaic is running"));
            }
            m_scopeonecore->cancelStageMosaic();
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("status"),
                            stageMosaicStatusToJson(m_scopeonecore->stageMosaicStatus()));
            return response;
        }

        if (type == QStringLiteral("skills"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("skills"), m_scopeonecore->skills());
            return response;
        }

        if (type == QStringLiteral("skill_status"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("status"), skillStatusToJson(m_scopeonecore->skillStatus()));
            return response;
        }

        if (type == QStringLiteral("episode_directory"))
        {
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("directory"), m_scopeonecore->episodeDirectory());
            return response;
        }

        if (type == QStringLiteral("set_episode_directory"))
        {
            QString error;
            if (!m_scopeonecore->setEpisodeDirectory(request.value(QStringLiteral("directory")).toString(), &error))
            {
                return errorResponse(type, error);
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("directory"), m_scopeonecore->episodeDirectory());
            return response;
        }

        if (type == QStringLiteral("halt"))
        {
            const QString reason = request.value(QStringLiteral("reason")).toString().trimmed();
            m_scopeonecore->halt(reason.isEmpty() ? QStringLiteral("A Local API client halted it") : reason);
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("haltReason"), m_scopeonecore->haltReason());
            return response;
        }

        if (type == QStringLiteral("cancel_skill"))
        {
            if (!m_scopeonecore->isSkillRunning())
            {
                return errorResponse(type, QStringLiteral("No skill is running"));
            }
            m_scopeonecore->cancelSkill();
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("status"), skillStatusToJson(m_scopeonecore->skillStatus()));
            return response;
        }

        if (type == QStringLiteral("processing_modules"))
        {
            const QList<scopeone::core::ScopeOneCore::ProcessingModuleInfo> modules =
                m_scopeonecore->processingModules();
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("bitDepth"),
                            static_cast<int>(m_scopeonecore->processingBitDepth()));
            response.insert(QStringLiteral("realTime"),
                            m_scopeonecore->isRealTimeProcessingEnabled());
            response.insert(QStringLiteral("realTimeSource"),
                            m_scopeonecore->realTimeProcessingSource());
            response.insert(QStringLiteral("modules"), processingModulesToJson(modules));
            QJsonArray availableModules;
            for (const auto& descriptor : m_scopeonecore->availableProcessingModules())
            {
                QJsonObject module = processingModuleDescriptorToJson(descriptor);
                const QString script = m_scopeonecore->pythonScriptOf(descriptor.id);
                if (!script.isEmpty())
                {
                    module.insert(QStringLiteral("script"), script);
                }
                availableModules.append(module);
            }
            response.insert(QStringLiteral("availableModules"), availableModules);
            QJsonArray providers;
            for (const auto& provider : m_scopeonecore->processingProviders())
            {
                QJsonObject item{{QStringLiteral("id"), provider.id},
                                 {QStringLiteral("name"), provider.name},
                                 {QStringLiteral("available"), provider.available()}};
                if (!provider.available())
                {
                    item.insert(QStringLiteral("unavailableReason"), provider.unavailableReason);
                }
                providers.append(item);
            }
            response.insert(QStringLiteral("providers"), providers);
            return response;
        }

        if (type == QStringLiteral("set_processing_bit_depth"))
        {
            const int bitDepth = request.value(QStringLiteral("bitDepth")).toInt(0);
            const bool ok = bitDepth == 8 || bitDepth == 16;
            QJsonObject response = makeResponse(type, ok);
            if (!ok)
            {
                response.insert(QStringLiteral("error"), QStringLiteral("bitDepth must be 8 or 16"));
                return response;
            }
            const auto depth = bitDepth == 16
                                   ? scopeone::core::ScopeOneCore::ProcessingBitDepth::Bit16
                                   : scopeone::core::ScopeOneCore::ProcessingBitDepth::Bit8;
            if (!m_scopeonecore->setProcessingBitDepth(depth))
            {
                response = makeResponse(type, false);
                return errorResponse(type,
                                m_scopeonecore->isRealTimeProcessingEnabled()
                                    ? QStringLiteral("Stop real-time processing before editing the pipeline")
                                    : QStringLiteral("Failed to set processing bit depth"));
            }
            response.insert(QStringLiteral("bitDepth"), bitDepth);
            return response;
        }

        if (type == QStringLiteral("set_realtime_processing"))
        {
            const bool enabled = request.value(QStringLiteral("enabled")).toBool(false);
            if (enabled && request.contains(QStringLiteral("cameraId"))
                && !m_scopeonecore->setRealTimeProcessingSource(
                    request.value(QStringLiteral("cameraId")).toString()))
            {
                return errorResponse(type,
                                QStringLiteral("Unknown processing source or processing is already running"));
            }
            if (!m_scopeonecore->setRealTimeProcessingEnabled(enabled))
            {
                return errorResponse(type,
                                enabled
                                    ? QStringLiteral("Add a processing module before starting real-time processing")
                                    : QStringLiteral("Failed to stop real-time processing"));
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("realTime"), m_scopeonecore->isRealTimeProcessingEnabled());
            response.insert(QStringLiteral("realTimeSource"),
                            m_scopeonecore->realTimeProcessingSource());
            return response;
        }

        if (type == QStringLiteral("add_python_script"))
        {
            QString error;
            const QStringList ids = m_scopeonecore->addPythonScript(
                request.value(QStringLiteral("path")).toString(), &error);
            if (ids.isEmpty())
            {
                return errorResponse(type, error);
            }
            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("moduleIds"), QJsonArray::fromStringList(ids));
            return response;
        }

        if (type == QStringLiteral("remove_python_script"))
        {
            QString error;
            if (!m_scopeonecore->removePythonScript(request.value(QStringLiteral("path")).toString(), &error))
            {
                return errorResponse(type, error);
            }
            return makeResponse(type, true);
        }

        if (type == QStringLiteral("add_processing_module"))
        {
            const QString moduleId = processingModuleIdFromJson(request.value(QStringLiteral("kind")));
            if (moduleId.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing or unknown processing module kind"));
            }
            if (!m_scopeonecore->addProcessingModule(moduleId))
            {
                return errorResponse(type,
                                m_scopeonecore->isRealTimeProcessingEnabled()
                                    ? QStringLiteral("Stop real-time processing before editing the pipeline")
                                    : QStringLiteral("Failed to add processing module"));
            }

            const QList<scopeone::core::ScopeOneCore::ProcessingModuleInfo> modules =
                m_scopeonecore->processingModules();
            const int index = modules.size() - 1;
            if (request.value(QStringLiteral("parameters")).isObject()
                && !m_scopeonecore->setProcessingModuleParameters(
                    index,
                    request.value(QStringLiteral("parameters")).toObject().toVariantMap()))
            {
                m_scopeonecore->removeProcessingModule(index);
                return errorResponse(type, QStringLiteral("Failed to set processing module parameters"));
            }

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("index"), index);
            response.insert(QStringLiteral("modules"), processingModulesToJson(m_scopeonecore->processingModules()));
            return response;
        }

        if (type == QStringLiteral("remove_processing_module"))
        {
            const int index = request.value(QStringLiteral("index")).toInt(-1);
            if (!m_scopeonecore->removeProcessingModule(index))
            {
                return errorResponse(type,
                                m_scopeonecore->isRealTimeProcessingEnabled()
                                    ? QStringLiteral("Stop real-time processing before editing the pipeline")
                                    : QStringLiteral("Failed to remove processing module"));
            }

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("modules"), processingModulesToJson(m_scopeonecore->processingModules()));
            return response;
        }

        if (type == QStringLiteral("set_processing_module_parameters"))
        {
            const int index = request.value(QStringLiteral("index")).toInt(-1);
            QJsonObject response = makeResponse(type, false);
            if (!request.value(QStringLiteral("parameters")).isObject())
            {
                return errorResponse(type, QStringLiteral("Missing parameters"));
            }
            if (!m_scopeonecore->setProcessingModuleParameters(
                index,
                request.value(QStringLiteral("parameters")).toObject().toVariantMap()))
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Failed to set processing module parameters"));
                if (m_scopeonecore->isRealTimeProcessingEnabled())
                {
                    response.insert(QStringLiteral("error"),
                                    QStringLiteral("Stop real-time processing before editing the pipeline"));
                }
                return response;
            }

            response = makeResponse(type, true);
            response.insert(QStringLiteral("modules"), processingModulesToJson(m_scopeonecore->processingModules()));
            return response;
        }

        if (type == QStringLiteral("reset_processing_module_state"))
        {
            const int index = request.value(QStringLiteral("index")).toInt(-1);
            QJsonObject response = makeResponse(type, m_scopeonecore->resetProcessingModuleState(index));
            if (!response.value(QStringLiteral("ok")).toBool())
            {
                response.insert(QStringLiteral("error"),
                                m_scopeonecore->isRealTimeProcessingEnabled()
                                    ? QStringLiteral("Stop real-time processing before editing the pipeline")
                                    : QStringLiteral("Failed to reset processing module state"));
            }
            return response;
        }

        if (type == QStringLiteral("experiment_document"))
        {
            const scopeone::core::ExperimentDocument document = createExperimentDocument();
            QString errorMessage;
            const bool ok = scopeone::core::validateExperimentDocument(document, &errorMessage);
            QJsonObject response = makeResponse(type, ok);
            if (!ok)
            {
                response.insert(QStringLiteral("error"), errorMessage);
                return response;
            }
            response.insert(QStringLiteral("document"),
                            scopeone::core::experimentDocumentToJson(document));
            return response;
        }

        if (type == QStringLiteral("validate_experiment"))
        {
            scopeone::core::ExperimentDocument document;
            QString errorMessage;
            const bool ok = experimentDocumentFromRequest(m_scopeonecore, request, document, errorMessage)
                && m_scopeonecore->checkPlanLimits(document.plan, &errorMessage);
            QJsonObject response = makeResponse(type, ok);
            if (!ok)
            {
                response.insert(QStringLiteral("error"), errorMessage);
                return response;
            }
            response.insert(QStringLiteral("valid"), true);
            response.insert(QStringLiteral("document"),
                            scopeone::core::experimentDocumentToJson(document));
            return response;
        }

        if (type == QStringLiteral("save_experiment"))
        {
            scopeone::core::ExperimentDocument document;
            QString errorMessage;
            const QString filePath = request.value(QStringLiteral("filePath")).toString().trimmed();
            const bool ok = experimentDocumentFromRequest(m_scopeonecore, request, document, errorMessage)
                && scopeone::core::saveExperimentDocument(filePath, document, &errorMessage);
            QJsonObject response = makeResponse(type, ok);
            if (!ok)
            {
                response.insert(QStringLiteral("error"), errorMessage);
                return response;
            }
            response.insert(QStringLiteral("filePath"), filePath);
            return response;
        }

        if (type == QStringLiteral("load_experiment"))
        {
            if (!m_scopeonecore->activeExperimentId().isEmpty())
            {
                return errorResponse(type,
                                QStringLiteral("Cannot replace the experiment document while an experiment is running"));
            }
            scopeone::core::ExperimentDocument document;
            QString errorMessage;
            const QString filePath = request.value(QStringLiteral("filePath")).toString().trimmed();
            const bool ok = scopeone::core::loadExperimentDocument(filePath, document, &errorMessage)
                && m_sceneModel->setDocument(document, &errorMessage);
            QJsonObject response = makeResponse(type, ok);
            if (!ok)
            {
                response.insert(QStringLiteral("error"), errorMessage);
                return response;
            }
            response.insert(QStringLiteral("filePath"), filePath);
            response.insert(QStringLiteral("document"),
                            scopeone::core::experimentDocumentToJson(document));
            return response;
        }

        if (type == QStringLiteral("start_experiment"))
        {
            scopeone::core::ExperimentDocument document;
            QString errorMessage;
            if (!experimentDocumentFromRequest(m_scopeonecore, request, document, errorMessage))
            {
                return errorResponse(type, errorMessage);
            }
            const QString experimentId = document.plan.experimentId;
            if (!m_scopeonecore->startExperiment(document, &errorMessage))
            {
                return errorResponse(type, errorMessage);
            }
            return experimentStatusResponse(type, experimentId);
        }

        if (type == QStringLiteral("experiment_status"))
        {
            return experimentStatusResponse(
                type,
                request.value(QStringLiteral("experimentId")).toString().trimmed());
        }

        if (type == QStringLiteral("pause_experiment"))
        {
            const QString experimentId = request.value(QStringLiteral("experimentId")).toString().trimmed();
            QString errorMessage;
            if (!m_scopeonecore->pauseExperiment(experimentId, request.value(QStringLiteral("paused")).toBool(true),
                                                 &errorMessage))
            {
                return errorResponse(type, errorMessage);
            }
            return experimentStatusResponse(type, experimentId);
        }

        if (type == QStringLiteral("cancel_experiment"))
        {
            const QString experimentId =
                request.value(QStringLiteral("experimentId")).toString().trimmed();
            if (experimentId.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing experimentId"));
            }
            QString errorMessage;
            if (!m_scopeonecore->cancelExperiment(experimentId, &errorMessage))
            {
                return errorResponse(type, errorMessage);
            }
            return experimentStatusResponse(type, experimentId);
        }

        if (type == QStringLiteral("session_info"))
        {
            const QString sessionId = request.value(QStringLiteral("sessionId")).toString().trimmed();
            const auto session = m_scopeonecore->recordingSession(sessionId);
            QJsonObject response = makeResponse(type, static_cast<bool>(session));
            if (!session)
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Unknown session"));
                return response;
            }

            response.insert(QStringLiteral("cameraIds"), QJsonArray::fromStringList(session->recordedCameraIds()));
            response.insert(QStringLiteral("frameCount"), session->recordedFrameCount());
            QJsonObject counts;
            for (const QString& cameraId : session->recordedCameraIds())
            {
                counts.insert(cameraId, session->recordedFrameCount(cameraId));
            }
            response.insert(QStringLiteral("frameCounts"), counts);
            return response;
        }

        if (type == QStringLiteral("session_close"))
        {
            const QString sessionId = request.value(QStringLiteral("sessionId")).toString().trimmed();
            const auto session = m_scopeonecore->recordingSession(sessionId);
            QJsonObject response = makeResponse(type, static_cast<bool>(session));
            if (!session)
            {
                response.insert(QStringLiteral("error"), QStringLiteral("Unknown session"));
                return response;
            }

            m_scopeonecore->closeRecordingSession(sessionId);
            return response;
        }

        if (type == QStringLiteral("latest_raw_frame")
            || type == QStringLiteral("layer_frame"))
        {
            const bool rawFrameRequest = type == QStringLiteral("latest_raw_frame");
            QString layerKey;
            QString errorMessage;
            const scopeone::core::ImageFrame frame = requestedFrame(request, layerKey, errorMessage);
            if (!frame.isValid())
            {
                return errorResponse(type, errorMessage);
            }

            const std::shared_ptr<FrameMemory> memory = frameMemory(socket);
            scopeone::core::ImageFrame exportedFrame;
            if (!memory->write(frame, exportedFrame, errorMessage))
            {
                return errorResponse(type,
                                errorMessage.isEmpty()
                                    ? (rawFrameRequest
                                           ? QStringLiteral("Failed to export latest raw frame")
                                           : QStringLiteral("Failed to export layer frame"))
                                    : errorMessage);
            }

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("mappingName"), memory->name());
            response.insert(QStringLiteral("mappingSize"), kFrameMappingSize);
            response.insert(QStringLiteral("layerKey"), layerKey);
            addFrameMetadata(response, exportedFrame);
            return response;
        }

        if (type == QStringLiteral("show_frame_mapping_as_layer"))
        {
            const QString cameraId = request.value(QStringLiteral("camera")).toString().trimmed();
            const QString layerId = request.value(QStringLiteral("layerId"))
                                        .toString(QStringLiteral("python_result"))
                                        .trimmed();
            const QString displayName = request.value(QStringLiteral("name"))
                                            .toString(QStringLiteral("Python Result"))
                                            .trimmed();
            if (layerId.isEmpty())
            {
                return errorResponse(type, QStringLiteral("Missing layerId"));
            }

            scopeone::core::ImageFrame frame;
            QString errorMessage;
            if (!frameMemory(socket)->read(cameraId, frame, errorMessage))
            {
                return errorResponse(type,
                                errorMessage.isEmpty()
                                    ? QStringLiteral("Failed to import frame")
                                    : errorMessage);
            }

            const scopeone::core::ImageFrame graphFrame =
                publishExternalApiFrame(m_scopeonecore, frame, errorMessage);
            if (!graphFrame.isValid())
            {
                return errorResponse(type, errorMessage);
            }

            const scopeone::core::ImageFrame previewFrame =
                m_scopeonecore->publishStaticFrame(layerId, graphFrame, displayName);
            if (!previewFrame.isValid())
            {
                return errorResponse(type, QStringLiteral("Failed to show frame as preview layer"));
            }
            const QString layerKey = scopeone::core::ScopeOneCore::staticLayerKey(layerId);

            QJsonObject response = makeResponse(type, true);
            response.insert(QStringLiteral("layerKey"), layerKey);
            addFrameMetadata(response, graphFrame);
            return response;
        }

        return errorResponse(type, QStringLiteral("Unknown request type"));
    }

    // Reads one required integer field
    bool LocalApiServer::intField(const QJsonObject& object, const QString& key, int& value)
    {
        const QJsonValue field = object.value(key);
        if (!field.isDouble())
        {
            return false;
        }
        const double number = field.toDouble();
        if (!std::isfinite(number)
            || std::trunc(number) != number
            || number < static_cast<double>((std::numeric_limits<int>::min)())
            || number > static_cast<double>((std::numeric_limits<int>::max)()))
        {
            return false;
        }
        value = static_cast<int>(number);
        return true;
    }

    // Returns the shared document or initializes a new draft
    scopeone::core::ExperimentDocument LocalApiServer::createExperimentDocument()
    {
        const scopeone::core::ExperimentDocument currentDocument = m_sceneModel->document();
        if (scopeone::core::validateExperimentDocument(currentDocument)
            && (currentDocument.runState == scopeone::core::ExperimentRunState::Draft
                || currentDocument.runState == scopeone::core::ExperimentRunState::Running))
        {
            return currentDocument;
        }

        scopeone::core::ExperimentDocument document;
        document.plan.experimentId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        document.plan.cameraIds = m_scopeonecore->cameraIds();
        document.plan.streamToDisk = false;
        document.plan.configPath = m_scopeonecore->loadedConfigurationPath();
        document.plan.configSha256 = m_scopeonecore->loadedConfigurationSha256();
        document.plan.processing = m_scopeonecore->processingRecipe();

        scopeone::core::filterRecordingPresentation(currentDocument, document.layers, document.markups);
        m_sceneModel->setDocument(document);
        return document;
    }

    // Builds one experiment status response from retained run state
    QJsonObject LocalApiServer::experimentStatusResponse(
        const QString& type,
        const QString& experimentId) const
    {
        if (experimentId.isEmpty())
        {
            return errorResponse(type, QStringLiteral("Missing experimentId"));
        }

        scopeone::core::ExperimentDocument experiment;
        if (!m_scopeonecore->experimentDocument(experimentId, experiment))
        {
            return errorResponse(type, QStringLiteral("Unknown experiment"));
        }

        QJsonObject response = makeResponse(type, true);
        response.insert(QStringLiteral("experimentId"), experimentId);
        response.insert(QStringLiteral("state"),
                        scopeone::core::experimentRunStateName(experiment.runState));
        response.insert(QStringLiteral("cancelRequested"),
                        m_scopeonecore->activeExperimentId() == experimentId
                            && m_scopeonecore->experimentCancelRequested());
        response.insert(QStringLiteral("paused"),
                        m_scopeonecore->activeExperimentId() == experimentId && m_scopeonecore->experimentPaused());
        response.insert(QStringLiteral("document"),
                        scopeone::core::experimentDocumentToJson(experiment));

        if (m_scopeonecore->activeExperimentId() == experimentId)
        {
            response.insert(QStringLiteral("progress"),
                            recordingProgressToJson(m_scopeonecore->recordingProgress()));
            response.insert(QStringLiteral("writer"),
                            recordingWriterStatusToJson(m_scopeonecore->recordingWriterStatus()));
        }

        const auto session = m_scopeonecore->recordingSession(experimentId);
        if (session)
        {
            response.insert(QStringLiteral("sessionId"), experimentId);
            response.insert(QStringLiteral("cameraIds"),
                            QJsonArray::fromStringList(session->recordedCameraIds()));
            response.insert(QStringLiteral("frameCount"), session->recordedFrameCount());
        }
        return response;
    }

    bool LocalApiServer::FrameMemory::write(
        const scopeone::core::ImageFrame& frame,
        scopeone::core::ImageFrame& exportedFrame,
        QString& errorMessage)
    {
        exportedFrame = {};
        if (!m_view)
        {
            errorMessage = QStringLiteral("Frame mapping is not available");
            return false;
        }
        const qint64 payloadBytes = frame.payloadByteCount();
        if (!frame.isValid()
            || payloadBytes <= 0
            || payloadBytes > scopeone::core::kSharedFrameMaxBytes)
        {
            errorMessage = QStringLiteral("Frame payload is invalid");
            return false;
        }

        scopeone::core::SharedFrameHeader header = scopeone::core::toSharedFrameHeader(frame);
        exportedFrame = frame;
        exportedFrame.cameraId = frame.cameraId.trimmed();
        exportedFrame.timestampNs = header.timestampNs;
        header.state = 1;
        std::memcpy(m_view, &header, sizeof(header));
        std::memcpy(m_view + scopeone::core::kSharedFrameHeaderSize,
                    frame.bytes.constData(),
                    static_cast<size_t>(payloadBytes));
        header.state = 2;
        std::memcpy(m_view, &header, sizeof(header));
        m_cameraId = frame.cameraId.trimmed();
        return true;
    }

    bool LocalApiServer::FrameMemory::read(const QString& cameraId,
                                           scopeone::core::ImageFrame& frame,
                                           QString& errorMessage)
    {
        if (!m_view)
        {
            errorMessage = QStringLiteral("Frame mapping is not available");
            return false;
        }

        scopeone::core::SharedFrameHeader header{};
        std::memcpy(&header, m_view, sizeof(header));
        if (header.state != 2)
        {
            errorMessage = QStringLiteral("Frame mapping does not contain a ready frame");
            return false;
        }

        const quint64 payloadBytes = static_cast<quint64>(header.stride) * header.height;
        if (payloadBytes == 0
            || payloadBytes > scopeone::core::kSharedFrameMaxBytes
            || payloadBytes > static_cast<quint64>((std::numeric_limits<qsizetype>::max)()))
        {
            errorMessage = QStringLiteral("Frame mapping payload is invalid");
            return false;
        }

        QByteArray payload;
        payload.resize(static_cast<qsizetype>(payloadBytes));
        std::memcpy(payload.data(),
                    m_view + scopeone::core::kSharedFrameHeaderSize,
                    static_cast<size_t>(payloadBytes));

        const QString resolvedCameraId = cameraId.trimmed().isEmpty()
                                             ? m_cameraId
                                             : cameraId.trimmed();
        frame = scopeone::core::imageFrameFromShared(resolvedCameraId, header, payload);
        if (!frame.isValid())
        {
            errorMessage = QStringLiteral("Frame mapping metadata is invalid");
            return false;
        }
        m_cameraId = frame.cameraId.trimmed();
        return true;
    }
} // namespace scopeone::core
