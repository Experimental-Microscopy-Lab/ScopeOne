#pragma once

#include "scopeone/ImageFrame.h"
#include "scopeone/scopeone_core_export.h"

#include <QList>
#include <QString>
#include <QVariant>
#include <QVariantMap>
#include <memory>
#include <utility>
#include <variant>

namespace scopeone::core
{
    enum class ProcessingParameterType
    {
        Integer,
        Real,
        Boolean,
        Choice,
        FilePath
    };

    struct ProcessingParameterChoice
    {
        QString name;
        QVariant value;
    };

    struct ProcessingParameterDescriptor
    {
        QString key;
        QString name;
        ProcessingParameterType type{ProcessingParameterType::Integer};
        QVariant defaultValue;
        QVariant minimum;
        QVariant maximum;
        QVariant step;
        int decimals{0};
        QList<ProcessingParameterChoice> choices;
        QString fileFilter;
        // Shown only while the choice parameter shownWithKey has one of shownWithValues
        QString shownWithKey;
        QList<int> shownWithValues;
        bool cpuOnly{false};
    };

    struct ProcessingModuleDescriptor
    {
        // The id of its provider, a dot and the operation, such as opencv.gaussian_blur
        QString id;
        QString name;
        int schemaVersion{1};
        QList<ProcessingParameterDescriptor> parameters;
        bool resettable{false};
        // Set by the registry from the provider that offers the module
        QString providerId;
    };

    // A source of processing modules: a library whose operations become modules, ScopeOne's own
    // algorithms, or the user's Python scripts. The modules of one that is unavailable are not offered.
    struct ProcessingProviderDescriptor
    {
        QString id;
        QString name;
        // Why the provider cannot be used on this computer, empty when it can
        QString unavailableReason;

        bool available() const { return unavailableReason.isEmpty(); }
    };

    struct ComplexFrame
    {
        QString sourceId;
        int width{0};
        int height{0};
        int stride{0};
        int sourceWidth{0};
        int sourceHeight{0};
        quint64 frameIndex{0};
        quint64 timestampNs{0};
        QByteArray real;
        QByteArray imaginary;

        bool isValid() const
        {
            const qint64 samples = static_cast<qint64>(stride) * height;
            const qint64 bytes = samples * static_cast<qint64>(sizeof(float));
            return width > 0 && height > 0 && stride >= width && bytes > 0
                && real.size() == bytes && imaginary.size() == bytes;
        }
    };

    using ProcessingValue = std::variant<ImageFrame, ComplexFrame>;

    struct ProcessingResult
    {
        ImageFrame frame;
        ProcessingValue value;
        QString error;
        // What the module measured on the frame, each a map of name, value and optional x and y in
        // image pixels. The result of a pipeline adds the id of its module to each as module.
        QVariantList measurements;

        ProcessingResult() = default;
        ProcessingResult(const ImageFrame& output, QString message = {})
            : frame(output), value(output), error(std::move(message)) {}
        ProcessingResult(ImageFrame&& output, QString message = {})
            : frame(output), value(std::move(output)), error(std::move(message)) {}
        ProcessingResult(ProcessingValue output, QString message = {})
            : value(std::move(output)), error(std::move(message))
        {
            if (std::holds_alternative<ImageFrame>(value))
            {
                frame = std::get<ImageFrame>(value);
            }
        }

        bool succeeded() const
        {
            if (!error.isEmpty())
            {
                return false;
            }
            if (std::holds_alternative<ComplexFrame>(value))
            {
                return std::get<ComplexFrame>(value).isValid();
            }
            return std::get<ImageFrame>(value).isValid();
        }

        bool hasImage() const
        {
            return std::holds_alternative<ImageFrame>(value)
                && std::get<ImageFrame>(value).isValid();
        }
    };

    class SCOPEONE_CORE_EXPORT ProcessingModule
    {
    public:
        virtual ~ProcessingModule() = default;

        bool isEnabled() const { return m_enabled; }
        void setEnabled(bool enabled) { m_enabled = enabled; }

        virtual QString id() const = 0;
        virtual QString name() const = 0;
        virtual QVariantMap parameters() const = 0;
        virtual void setParameters(const QVariantMap& parameters) = 0;
        virtual std::unique_ptr<ProcessingModule> createRuntime() const = 0;
        virtual bool resetState() { return false; }
        virtual ProcessingResult process(const ImageFrame& frame, int processingBitDepth) = 0;

        virtual ProcessingResult processValue(const ProcessingValue& input,
                                              int processingBitDepth)
        {
            if (!std::holds_alternative<ImageFrame>(input))
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Module requires an image input"));
            }
            return process(std::get<ImageFrame>(input), processingBitDepth);
        }

    private:
        bool m_enabled{true};
    };
}
