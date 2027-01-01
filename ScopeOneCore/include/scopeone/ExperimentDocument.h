#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QPointF>
#include <QRectF>
#include <QString>
#include "scopeone/ConfigSetting.h"
#include <QStringList>
#include <QVariantMap>
#include <QtGlobal>
#include <optional>
#include <vector>

#include "scopeone/ImageFrame.h"
#include "scopeone/scopeone_core_export.h"

namespace scopeone::core
{
    inline constexpr int kExperimentDocumentSchemaVersion = 2;
    inline constexpr int kProcessingModuleSchemaVersion = 1;

    enum class RecordingFormat
    {
        Tiff = 0,
        Binary = 1,
        OmeTiff = 2,
        OmeZarr = 3
    };

    enum class RecordingAxis
    {
        Time = 0,
        Z = 1,
        XY = 2,
        Channel = 3
    };

    // One channel of a multi-channel acquisition. Like a Micro-Manager channel it is a preset
    // of a configuration group that is applied before the image is taken.
    struct ChannelSetting
    {
        QString preset;
        // Configuration group of the preset. Empty uses the channel group of the plan.
        QString group;
        // Zero keeps the exposure of the plan
        double exposureMs{0.0};
        // Focus offset of this channel in micrometers
        double zOffsetUm{0.0};
        // False images this channel only at the middle Z position
        bool zStack{true};
        // Images this channel at every (skipFrames + 1)th time point
        int skipFrames{0};
        // Display colour of the channel as #RRGGBB. Empty leaves the choice to the viewer.
        QString color;
        // The device properties that the preset sets, read from the hardware when the
        // acquisition starts and stored with the images. Not part of the experiment document.
        std::vector<ConfigSetting> presetSettings;
        // The shutter that the preset selects, read with the settings. Empty when it selects none.
        QString shutter;
        // Camera that takes this channel. Empty uses every camera of the plan. The other
        // cameras leave the planes of the channel empty.
        QString cameraId;
    };

    enum class ProcessingBitDepth
    {
        Bit8 = 8,
        Bit16 = 16
    };

    enum class ExperimentRunState
    {
        Draft,
        Running,
        Completed,
        Canceled,
        Failed
    };

    enum class DocumentLayerKind
    {
        Raw,
        Processed,
        Tool,
        Static,
        Gallery
    };

    enum class DocumentMarkupType
    {
        Line,
        Rect
    };

    enum class DocumentMarkupRole
    {
        Generic,
        CrossSection,
        Roi,
        Measurement
    };

    struct ProcessingModuleRecipe
    {
        QString moduleId;
        // The Python script of the module, which is added when its modules are not there yet.
        // Empty for a module of Core.
        QString script;
        int schemaVersion{kProcessingModuleSchemaVersion};
        QVariantMap parameters;
        bool enabled{true};
    };

    struct ProcessingRecipe
    {
        ProcessingBitDepth bitDepth{ProcessingBitDepth::Bit16};
        // The shared pipeline, which every camera without a pipeline of its own runs
        QList<ProcessingModuleRecipe> modules;
        // The pipelines of the cameras that have their own, by camera
        QMap<QString, QList<ProcessingModuleRecipe>> cameraPipelines;
    };

    struct ExperimentPlan
    {
        int schemaVersion{kExperimentDocumentSchemaVersion};
        QString experimentId;
        QStringList cameraIds;
        RecordingFormat format{RecordingFormat::OmeTiff};
        bool streamToDisk{true};
        bool enableCompression{false};
        int compressionLevel{6};
        // Write OME-Zarr resolution levels so large images open quickly in viewers
        bool enablePyramid{false};
        int framesPerBurst{1};
        bool burstMode{false};
        int targetBursts{1};
        double burstIntervalMs{0.0};
        double mdaIntervalMs{0.0};
        // Interval after each time point except the last one, for acquisitions whose time
        // points are not evenly spaced. Either empty, or framesPerBurst - 1 long and then
        // used instead of mdaIntervalMs.
        std::vector<double> timeIntervalsMs;
        double exposureMs{0.0};
        double pixelSizeUm{0.0};
        std::vector<RecordingAxis> order{RecordingAxis::Time, RecordingAxis::Z, RecordingAxis::XY};
        // The shape of an image read from a file, when the file says how its planes are arranged.
        // Zero means that it does not, and the shape then follows from the Z positions and channels.
        int stackChannels{0};
        int stackSlices{0};
        int stackFrames{0};
        // The letters T, Z and C from the slowest to the fastest changing axis
        QString stackOrder;
        std::vector<QPointF> positions;
        // Names of the positions and the focus position of each one. Either list is empty or
        // as long as positions; a position without a name is called Position N. A position with
        // a focus position moves the focus there.
        std::vector<QString> positionLabels;
        std::vector<std::optional<double>> positionZ;
        std::vector<double> zPositions;
        // As the Relative Z of Micro-Manager: the Z positions are offsets from the focus position
        // of the position, or from the focus at the start of the acquisition for a position
        // without one. Otherwise they are absolute and the focus positions of the positions are
        // not used for the Z stack.
        bool relativeZ{false};
        // Configuration group whose presets are the channels
        QString channelGroup;
        std::vector<ChannelSetting> channels;
        // Keep the shutter open between the Z positions or between the channels, instead of
        // opening it for every image
        bool keepShutterOpenSlices{false};
        bool keepShutterOpenChannels{false};
        // Run the autofocus device before the first image of each position at a time point.
        // With autofocusEveryFrames above 1 it runs at every Nth time point only. It focuses at
        // the focus position the Z positions are offsets from, and the images of that position
        // are then taken around where it found the focus, so it needs relative Z positions.
        bool autofocus{false};
        int autofocusEveryFrames{0};
        // Let the hardware time the Z slices: the focus device steps through its positions on
        // the triggers of the camera, which takes the slices in one sequence acquisition. It is
        // used for the slices of a block where the focus device and the camera both support
        // sequences, and the slices are taken one by one otherwise.
        bool hardwareSequencing{false};
        // Free text that is stored with the acquisition
        QString comment;
        QString saveDir;
        QString baseName;
        QString metadataFileName;
        QString configPath;
        QString configSha256;
        ProcessingRecipe processing;
        QJsonObject userMetadata;
    };

    struct AcquisitionEvent
    {
        quint64 sequenceIndex{0};
        int burstIndex{0};
        int timeIndex{0};
        int zIndex{0};
        int positionIndex{0};
        double x{0.0};
        double y{0.0};
        double z{0.0};
        bool hasXY{false};
        bool hasZ{false};
        double exposureMs{0.0};
        qint64 minimumStartTimeMs{0};
        QStringList cameraIds;
        // Channel of a multi-channel acquisition; the preset is empty without channels
        int channelIndex{0};
        QString channelGroup;
        QString channelPreset;
        // Offset of the image from the focus position at the start of the acquisition, the
        // relative Z position and the offset of the channel, for an event without its own Z
        double zOffsetUm{0.0};
        // The part of z that is the relative Z position and the offset of the channel, so that the
        // autofocus focuses at z - zSliceUm, the focus position of the position. Derived from the plan.
        double zSliceUm{0.0};
        // The shutter is closed after this event. Derived from the plan when the events are built,
        // so it is not part of the experiment document.
        bool closeShutterAfter{false};
        // The autofocus runs before this event
        bool autofocusBefore{false};
        // The Z slices of the plan may be taken in one hardware sequence. Derived from the plan.
        bool hardwareSequencing{false};
        // The times of this event and the next ones count from its start, as at the start of the
        // time series of each position when the positions are outside the time points. Derived
        // from the plan.
        bool resetClock{false};
        // A hook reply changed X, Y, Z or the exposure, so the coordinates may leave the plan
        bool changedByHook{false};
        // Where the focus was when the image was taken: the planned Z with the shift the autofocus
        // found at the position, or the focus an offset of an event without Z was taken from
        std::optional<double> focusZUm;
    };

    struct FrameRecord
    {
        QString cameraId;
        int width{0};
        int height{0};
        int bitsPerSample{0};
        ImagePixelFormat pixelFormat{ImagePixelFormat::Invalid};
        quint64 frameIndex{0};
        quint64 timestampNs{0};
        int sourceRoiX{0};
        int sourceRoiY{0};
        int sourceRoiWidth{0};
        int sourceRoiHeight{0};
    };

    struct AcquisitionEventRecord
    {
        AcquisitionEvent event;
        quint64 startedTimestampNs{0};
        quint64 completedTimestampNs{0};
        bool succeeded{false};
        QString errorMessage;
        QHash<QString, FrameRecord> frames;
    };

    struct SoftwareSnapshot
    {
        QString applicationVersion;
        QString coreVersion;
        QString mmCoreVersion;
        QString libTiffVersion;
        QString zlibVersion;
        QString operatingSystem;
    };

    struct RecordingFileManifest
    {
        QString rawPath;
        QString frameInfoPath;
        qint64 framesWritten{0};
    };

    struct RecordingOutputManifest
    {
        bool streamedToDisk{false};
        QHash<QString, RecordingFileManifest> files;

        void clearFiles() { files.clear(); }
    };

    struct SCOPEONE_CORE_EXPORT ImageTransform2D
    {
        double m11{1.0};
        double m12{0.0};
        double m21{0.0};
        double m22{1.0};
        double dx{0.0};
        double dy{0.0};

        QPointF map(const QPointF& point) const;
        bool inverted(ImageTransform2D& inverse) const;
    };

    struct LayerDisplayState
    {
        bool visible{false};
        int opacityPercent{100};
        double gamma{1.0};
        QString colormap{QStringLiteral("Gray")};
        QString blending{QStringLiteral("Translucent")};
        int levelMin{0};
        int levelMax{255};
        int levelDomainMax{255};
    };

    struct DocumentLayer
    {
        QString id;
        QString sourceId;
        QString name;
        DocumentLayerKind kind{DocumentLayerKind::Raw};
        int width{0};
        int height{0};
        ImageTransform2D pixelToSensor;
        LayerDisplayState display;
    };

    struct DocumentMarkup
    {
        QString id;
        DocumentMarkupType type{DocumentMarkupType::Line};
        DocumentMarkupRole role{DocumentMarkupRole::Generic};
        QString layerId;
        QString label;
        QPointF start;
        QPointF end;
        QRectF rect;
        bool visible{true};
        bool selected{false};
    };

    struct ExperimentDocument
    {
        int schemaVersion{kExperimentDocumentSchemaVersion};
        ExperimentPlan plan;
        ExperimentRunState runState{ExperimentRunState::Draft};
        quint64 startedTimestampNs{0};
        quint64 completedTimestampNs{0};
        QString errorMessage;
        SoftwareSnapshot software;
        QJsonObject deviceProperties;
        QList<AcquisitionEventRecord> events;
        RecordingOutputManifest output;
        QList<DocumentLayer> layers;
        QList<DocumentMarkup> markups;
        // The Local API requests and trigger actions that led to and ran during the recording,
        // each with time, origin, operation, parameters, success and error
        QJsonArray actionLog;

        RecordingFileManifest& ensureFile(const QString& cameraId)
        {
            return output.files[cameraId.trimmed()];
        }

        void clearOutput() { output.clearFiles(); }
    };

    SCOPEONE_CORE_EXPORT QString recordingAxisName(RecordingAxis axis);
    SCOPEONE_CORE_EXPORT QString experimentRunStateName(ExperimentRunState state);
    SCOPEONE_CORE_EXPORT QString documentLayerKindName(DocumentLayerKind kind);
    SCOPEONE_CORE_EXPORT QString documentMarkupTypeName(DocumentMarkupType type);
    SCOPEONE_CORE_EXPORT QString documentMarkupRoleName(DocumentMarkupRole role);

    SCOPEONE_CORE_EXPORT bool validateExperimentPlan(const ExperimentPlan& plan, QString* errorMessage = nullptr);
    // Whether two recipes process the same way
    SCOPEONE_CORE_EXPORT bool processingRecipesEqual(const ProcessingRecipe& left, const ProcessingRecipe& right);
    SCOPEONE_CORE_EXPORT bool validateExperimentDocument(const ExperimentDocument& document,
                                                         QString* errorMessage = nullptr);
    // The layers of presentation that hold an image and the markups on them, which is the
    // display state an experiment or a recording keeps
    SCOPEONE_CORE_EXPORT void filterRecordingPresentation(const ExperimentDocument& presentation,
                                                          QList<DocumentLayer>& layers,
                                                          QList<DocumentMarkup>& markups);
    // Name of a position as it appears in the output and the OME metadata
    SCOPEONE_CORE_EXPORT QString positionName(const ExperimentPlan& plan, int positionIndex);
    // Configuration group of the preset of a channel: its own, else the channel group of the plan
    SCOPEONE_CORE_EXPORT QString channelGroupOf(const ExperimentPlan& plan, const ChannelSetting& channel);
    // Where the focus goes for an image, as the events of the plan give it
    struct EventFocus
    {
        bool hasZ{false};
        double z{0.0};
        double zOffsetUm{0.0};
        double zSliceUm{0.0};
    };
    SCOPEONE_CORE_EXPORT EventFocus eventFocus(const ExperimentPlan& plan, int positionIndex, int zIndex,
                                               const ChannelSetting* channel);
    // Index of the Z position that a channel without a Z stack images, the middle one as in
    // Micro-Manager and useq-schema
    SCOPEONE_CORE_EXPORT int middleZIndex(const ExperimentPlan& plan);

    // Order of the time, Z and channel axes of the plan from the slowest to the fastest
    // changing one, as the letters T, Z and C. Every letter appears exactly once.
    SCOPEONE_CORE_EXPORT QString omeAcquisitionOrder(const ExperimentPlan& plan);

    // How the planes of an image are arranged along the channel, Z and time axes
    struct StackShape
    {
        int channels{1};
        int slices{1};
        int frames{1};
        // The letters T, Z and C from the slowest to the fastest changing axis
        QString order{QStringLiteral("TZC")};

        int axisSize(QChar axis) const
        {
            return axis == QLatin1Char('C') ? channels : axis == QLatin1Char('Z') ? slices : frames;
        }
        int& axisSize(QChar axis)
        {
            return axis == QLatin1Char('C') ? channels : axis == QLatin1Char('Z') ? slices : frames;
        }
        int axisCount() const { return (channels > 1) + (slices > 1) + (frames > 1); }
        // At least two axes with more than one step, so one slider is not enough
        bool isHyperstack() const { return axisCount() >= 2; }
    };

    // The number of a plane, counting the planes in the order of the shape
    inline int planeIndex(const StackShape& shape, int c, int z, int t)
    {
        int index = 0;
        for (const QChar letter : shape.order)
        {
            const int position = letter == QLatin1Char('C') ? c : (letter == QLatin1Char('Z') ? z : t);
            index = index * shape.axisSize(letter) + position;
        }
        return index;
    }

    // Where a plane lies along the channel, Z and time axes
    inline void coordinates(const StackShape& shape, int index, int& c, int& z, int& t)
    {
        c = z = t = 0;
        for (int i = shape.order.size() - 1; i >= 0; --i)
        {
            const QChar letter = shape.order.at(i);
            const int size = shape.axisSize(letter);
            int& position = letter == QLatin1Char('C') ? c : (letter == QLatin1Char('Z') ? z : t);
            position = index % size;
            index /= size;
        }
    }
    // The shape of the planes of a session. Without a shape known from the file, and when the plan has
    // several positions or the planes do not fill the axes, the planes are a single series.
    SCOPEONE_CORE_EXPORT StackShape stackShapeOf(const ExperimentPlan& plan, int planeCount);

    // Whether the plan needs an event for every image rather than a stream of preview frames.
    // Anything that sets up the hardware between images needs an event for every image, and so
    // do a timed series and any series while hooks are set, as hooks run only at events.
    SCOPEONE_CORE_EXPORT bool planNeedsMdaEvents(const ExperimentPlan& plan, bool hooked);

    // Position of an event among the planes of one OME image, counting from zero
    SCOPEONE_CORE_EXPORT quint64 omePlaneIndex(const ExperimentPlan& plan, const AcquisitionEvent& event);

    SCOPEONE_CORE_EXPORT QList<AcquisitionEvent> buildAcquisitionEvents(const ExperimentPlan& plan,
                                                                       int burstIndex = 0,
                                                                       QString* errorMessage = nullptr);
    SCOPEONE_CORE_EXPORT FrameRecord frameRecordFromImageFrame(const ImageFrame& frame);
    SCOPEONE_CORE_EXPORT ImageTransform2D imagePixelToSensorTransform(const ImageFrame& frame);

    // A recipe as it appears in the processing field of a plan, which is also how presets keep it
    SCOPEONE_CORE_EXPORT QJsonObject processingRecipeToJson(const ProcessingRecipe& recipe);
    SCOPEONE_CORE_EXPORT bool processingRecipeFromJson(const QJsonObject& object,
                                                       ProcessingRecipe& recipe,
                                                       QString* errorMessage = nullptr);
    SCOPEONE_CORE_EXPORT QJsonObject experimentDocumentToJson(const ExperimentDocument& document);
    SCOPEONE_CORE_EXPORT bool experimentDocumentFromJson(const QJsonObject& object,
                                                         ExperimentDocument& document,
                                                         QString* errorMessage = nullptr);
    SCOPEONE_CORE_EXPORT QByteArray serializeExperimentDocument(const ExperimentDocument& document);
    SCOPEONE_CORE_EXPORT bool deserializeExperimentDocument(const QByteArray& json,
                                                            ExperimentDocument& document,
                                                            QString* errorMessage = nullptr);
    SCOPEONE_CORE_EXPORT bool saveExperimentDocument(const QString& filePath,
                                                     const ExperimentDocument& document,
                                                     QString* errorMessage = nullptr);
    SCOPEONE_CORE_EXPORT bool loadExperimentDocument(const QString& filePath,
                                                     ExperimentDocument& document,
                                                     QString* errorMessage = nullptr);
}
