#include "scopeone/ProcessingTypes.h"

#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/processing/ProcessingParameters.h"
#include "internal/FrameBufferUtils.h"
#include "internal/clesperanto/Clesperanto.h"

#include <opencv2/core.hpp>

namespace scopeone::core::internal::clesperanto
{
    // Spots as the local maxima of the difference of Gaussians of the frame, with clEsperanto. A
    // maximum counts as a spot when it is the largest value within the radius and its difference of
    // Gaussians is above the threshold. Each spot is measured as spot, with its difference of
    // Gaussians as value and its position; the frame passes unchanged.
    class SpotDetectionModule : public ProcessingModule
    {
    public:
        QString id() const override { return QStringLiteral("clesperanto.spot_detection"); }

        QString name() const override { return QStringLiteral("Spot Detection"); }

        QVariantMap parameters() const override
        {
            return {{QStringLiteral("sigma1"), m_sigma1},
                    {QStringLiteral("sigma2"), m_sigma2},
                    {QStringLiteral("radius"), m_radius},
                    {QStringLiteral("threshold"), m_threshold}};
        }

        void setParameters(const QVariantMap& parameters) override
        {
            if (parameters.contains(QStringLiteral("sigma1")))
            {
                m_sigma1 = parameters.value(QStringLiteral("sigma1")).toDouble();
            }
            if (parameters.contains(QStringLiteral("sigma2")))
            {
                m_sigma2 = parameters.value(QStringLiteral("sigma2")).toDouble();
            }
            if (parameters.contains(QStringLiteral("radius")))
            {
                m_radius = parameters.value(QStringLiteral("radius")).toInt();
            }
            if (parameters.contains(QStringLiteral("threshold")))
            {
                m_threshold = parameters.value(QStringLiteral("threshold")).toDouble();
            }
        }

        std::unique_ptr<ProcessingModule> createRuntime() const override
        {
            auto module = std::make_unique<SpotDetectionModule>();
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
                const auto s1 = static_cast<float>(m_sigma1);
                const auto s2 = static_cast<float>(m_sigma2);
                const auto radius = static_cast<float>(m_radius);
                const auto dog = cle::tier2::difference_of_gaussian_func(gpu(), uploadFloat(workingFrame), nullptr,
                                                                         s1, s1, 0, s2, s2, 0);
                const auto maxima = cle::tier2::detect_maxima_box_func(gpu(), dog, nullptr, radius, radius, 0);
                const cv::Mat values = download(dog);
                cv::Mat peaks;
                download(maxima).convertTo(peaks, CV_8U);
                peaks.setTo(0, values <= m_threshold);
                std::vector<cv::Point> points;
                cv::findNonZero(peaks, points);

                ProcessingResult result(workingFrame);
                result.measurements.reserve(static_cast<qsizetype>(points.size()));
                for (const cv::Point& point : points)
                {
                    result.measurements.append(QVariantMap{{QStringLiteral("name"), QStringLiteral("spot")},
                                                           {QStringLiteral("value"), values.at<float>(point)},
                                                           {QStringLiteral("x"), point.x},
                                                           {QStringLiteral("y"), point.y}});
                }
                return result;
            }
            catch (const std::exception& e)
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Spot detection failed: %1").arg(e.what()));
            }
        }

    private:
        // Sigma 2 is 1.6 times sigma 1, the ratio at which the difference of Gaussians approximates
        // the Laplacian of Gaussian (Marr and Hildreth); sigma 1 near the spot's own sigma
        double m_sigma1{2.0};
        double m_sigma2{3.2};
        int m_radius{3};
        double m_threshold{0.0};
    };

    SCOPEONE_REGISTER_PROCESSING_MODULE_ON(
        SpotDetectionModule,
        "clesperanto",
        GPU,
        gpuAvailable,
        QStringLiteral("clesperanto.spot_detection"),
        QStringLiteral("Spot Detection"),
        1,
        {realParameter("sigma1", "Sigma 1", 2.0, 0.0, 50.0, 0.1, 1),
         realParameter("sigma2", "Sigma 2", 3.2, 0.0, 100.0, 0.1, 1),
         integerParameter("radius", "Radius", 3, 1, 50),
         realParameter("threshold", "Threshold", 0.0, 0.0, 65535.0, 10.0, 1)})
}
