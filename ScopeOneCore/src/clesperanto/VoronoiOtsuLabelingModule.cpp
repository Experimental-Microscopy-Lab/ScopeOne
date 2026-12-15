#include "scopeone/ProcessingTypes.h"

#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/processing/ProcessingParameters.h"
#include "internal/FrameBufferUtils.h"
#include "internal/clesperanto/Clesperanto.h"

namespace scopeone::core::internal::clesperanto
{
    // clEsperanto's Voronoi-Otsu labeling: objects found from the local maxima of the frame blurred
    // by the spot sigma, outlined by an Otsu threshold of the frame blurred by the outline sigma.
    // The output gives every object its own number, 0 being the background, and the number of
    // objects is measured as objects.
    class VoronoiOtsuLabelingModule : public ProcessingModule
    {
    public:
        QString id() const override { return QStringLiteral("clesperanto.voronoi_otsu_labeling"); }

        QString name() const override { return QStringLiteral("Voronoi-Otsu Labeling"); }

        QVariantMap parameters() const override
        {
            return {{QStringLiteral("spot_sigma"), m_spotSigma},
                    {QStringLiteral("outline_sigma"), m_outlineSigma}};
        }

        void setParameters(const QVariantMap& parameters) override
        {
            if (parameters.contains(QStringLiteral("spot_sigma")))
            {
                m_spotSigma = parameters.value(QStringLiteral("spot_sigma")).toDouble();
            }
            if (parameters.contains(QStringLiteral("outline_sigma")))
            {
                m_outlineSigma = parameters.value(QStringLiteral("outline_sigma")).toDouble();
            }
        }

        std::unique_ptr<ProcessingModule> createRuntime() const override
        {
            auto module = std::make_unique<VoronoiOtsuLabelingModule>();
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
                const auto labels = cle::tier7::voronoi_otsu_labeling_func(
                    gpu(), uploadFloat(workingFrame), nullptr, static_cast<float>(m_spotSigma),
                    static_cast<float>(m_outlineSigma));
                const cv::Mat pixels = download(labels);
                double objects = 0;
                cv::minMaxLoc(pixels, nullptr, &objects);
                ProcessingResult result(frameLike(workingFrame, pixels));
                result.measurements.append(QVariantMap{{QStringLiteral("name"), QStringLiteral("objects")},
                                                       {QStringLiteral("value"), objects}});
                return result;
            }
            catch (const std::exception& e)
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Labeling failed: %1").arg(e.what()));
            }
        }

    private:
        double m_spotSigma{2.0};
        double m_outlineSigma{2.0};
    };

    SCOPEONE_REGISTER_PROCESSING_MODULE_ON(
        VoronoiOtsuLabelingModule,
        "clesperanto",
        GPU,
        gpuAvailable,
        QStringLiteral("clesperanto.voronoi_otsu_labeling"),
        QStringLiteral("Voronoi-Otsu Labeling"),
        1,
        {realParameter("spot_sigma", "Spot sigma", 2.0, 0.0, 50.0, 0.5, 1),
         realParameter("outline_sigma", "Outline sigma", 2.0, 0.0, 50.0, 0.5, 1)})
}
