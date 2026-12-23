#include "scopeone/ProcessingTypes.h"

#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/processing/ProcessingParameters.h"
#include "internal/FrameBufferUtils.h"

#include <utility>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace scopeone::core::internal
{
    class GaussianBlurModule : public ProcessingModule
    {
    public:
        QString id() const override { return QStringLiteral("opencv.gaussian_blur"); }
        QString name() const override { return "Gaussian Blur"; }
        QVariantMap parameters() const override;
        void setParameters(const QVariantMap& params) override;
        std::unique_ptr<ProcessingModule> createRuntime() const override;
        ProcessingResult process(const ImageFrame& frame, int processingBitDepth) override;

    private:
        int m_kernelSize{3};
        double m_sigma{0.0};
    };
}

namespace scopeone::core::internal
{
    // Creates an independent Gaussian blur runtime
    std::unique_ptr<ProcessingModule> GaussianBlurModule::createRuntime() const
    {
        auto module = std::make_unique<GaussianBlurModule>();
        module->setParameters(parameters());
        return module;
    }

    // Applies Gaussian blur to one mono frame
    ProcessingResult GaussianBlurModule::process(const ImageFrame& frame, int processingBitDepth)
    {
        if (!frame.isValid())
        {
            return ProcessingResult(ImageFrame{}, QStringLiteral("Invalid input"));
        }

        try
        {
            ImageFrame workingFrame;
            if (!convertFrameForProcessing(frame, workingFrame, processingBitDepth))
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Unsupported input frame"));
            }

            const int cvType = workingFrame.isMono16() ? CV_16UC1 : CV_8UC1;
            const cv::Mat src = frameMatView(workingFrame);
            QByteArray bytes = workingFrame.isMono16()
                                   ? allocatePixelBytes<quint16>(workingFrame.width, workingFrame.height)
                                   : allocatePixelBytes<uchar>(workingFrame.width, workingFrame.height);
            if (bytes.isEmpty())
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Failed to allocate Gaussian blur output"));
            }
            cv::Mat blurred(workingFrame.height,
                            workingFrame.width,
                            cvType,
                            bytes.data(),
                            static_cast<size_t>(workingFrame.width) * workingFrame.bytesPerPixel());
            cv::GaussianBlur(src, blurred, cv::Size(m_kernelSize, m_kernelSize), m_sigma, m_sigma);

            return {makeFrameLike(workingFrame, blurred.cols, blurred.rows, std::move(bytes)), {}};
        }
        catch (const std::exception& e)
        {
            return ProcessingResult(ImageFrame{}, QString("Gaussian blur failed: %1").arg(e.what()));
        }
    }

    // Returns the current blur parameters
    QVariantMap GaussianBlurModule::parameters() const
    {
        QVariantMap params;
        params["kernel_size"] = m_kernelSize;
        params["sigma"] = m_sigma;
        return params;
    }

    // Updates the blur kernel and sigma parameters
    void GaussianBlurModule::setParameters(const QVariantMap& params)
    {
        if (params.contains("kernel_size"))
        {
            int kernelSize = qMax(1, params.value("kernel_size").toInt());
            if ((kernelSize % 2) == 0)
            {
                ++kernelSize;
            }
            m_kernelSize = kernelSize;
        }
        if (params.contains("sigma"))
        {
            m_sigma = qMax(0.0, params.value("sigma").toDouble());
        }
    }
} // namespace scopeone::core::internal

namespace scopeone::core::internal
{
    SCOPEONE_REGISTER_PROCESSING_MODULE(
        GaussianBlurModule,
        "opencv",
        QStringLiteral("opencv.gaussian_blur"),
        QStringLiteral("Gaussian Blur"),
        1,
        {integerParameter("kernel_size", "Kernel size", 3, 1, 99, 2),
         realParameter("sigma", "Sigma", 0.0, 0.0, 100.0, 0.1, 2)})
}
