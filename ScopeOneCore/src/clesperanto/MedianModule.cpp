#include "scopeone/ProcessingTypes.h"

#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/processing/ProcessingParameters.h"
#include "internal/FrameBufferUtils.h"
#include "internal/clesperanto/Clesperanto.h"

namespace scopeone::core::internal::clesperanto
{
    // clEsperanto's median over a disk of the given radius, as Fiji's Median. Unlike OpenCV, which
    // filters 16-bit frames only with a kernel of 3 or 5, any radius works on every bit depth.
    class MedianModule : public ProcessingModule
    {
    public:
        QString id() const override { return QStringLiteral("clesperanto.median"); }

        QString name() const override { return QStringLiteral("Median"); }

        QVariantMap parameters() const override
        {
            return {{QStringLiteral("radius"), m_radius}};
        }

        void setParameters(const QVariantMap& parameters) override
        {
            if (parameters.contains(QStringLiteral("radius")))
            {
                m_radius = parameters.value(QStringLiteral("radius")).toInt();
            }
        }

        std::unique_ptr<ProcessingModule> createRuntime() const override
        {
            auto module = std::make_unique<MedianModule>();
            module->setParameters(parameters());
            return module;
        }

        ProcessingResult process(const ImageFrame& frame, int processingBitDepth) override
        {
            ImageFrame workingFrame;
            if (!frame.isValid() || !convertFrameForProcessing(frame, workingFrame, processingBitDepth))
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Unsupported input frame"));
            }
            try
            {
                const auto radius = static_cast<float>(m_radius);
                const auto result = cle::tier1::median_sphere_func(gpu(), uploadFloat(workingFrame), nullptr,
                                                                   radius, radius, 0);
                return {frameLike(workingFrame, download(result)), {}};
            }
            catch (const std::exception& e)
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Median failed: %1").arg(e.what()));
            }
        }

    private:
        int m_radius{2};
    };

    // clEsperanto takes fewer than 1000 pixels in the disk, so a radius of at most 17
    SCOPEONE_REGISTER_PROCESSING_MODULE_ON(
        MedianModule,
        "clesperanto",
        GPU,
        gpuAvailable,
        QStringLiteral("clesperanto.median"),
        QStringLiteral("Median"),
        1,
        {integerParameter("radius", "Radius", 2, 1, 17)})
}
