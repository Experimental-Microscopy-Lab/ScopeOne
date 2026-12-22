#include "scopeone/ProcessingTypes.h"

#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/processing/ProcessingParameters.h"
#include "internal/FrameBufferUtils.h"

#include <utility>
#include <opencv2/core.hpp>
#include <opencv2/core/ocl.hpp>
#include <opencv2/imgproc.hpp>

namespace scopeone::core::internal
{
    // OpenCV's median filter, on the CPU with cv::Mat, or on the GPU with cv::UMat through
    // OpenCV's transparent API, which runs the same function on an OpenCL device
    template <typename Matrix>
    class MedianBlurModule : public ProcessingModule
    {
    public:
        static constexpr bool kTapi = std::is_same_v<Matrix, cv::UMat>;

        QString id() const override { return QStringLiteral("opencv.median_blur"); }

        QString name() const override { return QStringLiteral("Median Blur"); }

        QVariantMap parameters() const override
        {
            return {{QStringLiteral("kernel_size"), m_kernelChoice}};
        }

        void setParameters(const QVariantMap& parameters) override
        {
            if (parameters.contains(QStringLiteral("kernel_size")))
            {
                m_kernelChoice = parameters.value(QStringLiteral("kernel_size")).toInt();
            }
        }

        std::unique_ptr<ProcessingModule> createRuntime() const override
        {
            auto module = std::make_unique<MedianBlurModule>();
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
                QByteArray bytes(static_cast<qsizetype>(workingFrame.width) * workingFrame.height
                                     * workingFrame.bytesPerPixel(),
                                 Qt::Uninitialized);
                cv::Mat output(workingFrame.height, workingFrame.width,
                               workingFrame.isMono16() ? CV_16UC1 : CV_8UC1, bytes.data());
                // OpenCV filters 16-bit frames only with a kernel of 3 or 5
                const int kernelSize = m_kernelChoice == 1 ? 5 : 3;
                if constexpr (kTapi)
                {
                    cv::UMat source;
                    cv::UMat filtered;
                    frameMatView(workingFrame).copyTo(source);
                    cv::medianBlur(source, filtered, kernelSize);
                    filtered.copyTo(output);
                }
                else
                {
                    cv::medianBlur(frameMatView(workingFrame), output, kernelSize);
                }
                return {makeFrameLike(workingFrame, workingFrame.width, workingFrame.height, std::move(bytes)), {}};
            }
            catch (const std::exception& e)
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Median blur failed: %1").arg(e.what()));
            }
        }

    private:
        // The index of the choice: 0 for a 3 x 3 kernel, 1 for 5 x 5
        int m_kernelChoice{0};
    };

    namespace
    {
        using CpuMedianBlurModule = MedianBlurModule<cv::Mat>;
        using GpuMedianBlurModule = MedianBlurModule<cv::UMat>;

        bool openClAvailable()
        {
            return cv::ocl::haveOpenCL() && cv::ocl::Device::getDefault().available();
        }
    }

    SCOPEONE_REGISTER_PROCESSING_MODULE_ON(
        CpuMedianBlurModule,
        "opencv",
        CPU,
        nullptr,
        QStringLiteral("opencv.median_blur"),
        QStringLiteral("Median Blur"),
        1,
        {choiceParameter("kernel_size", "Kernel size", 0, {"3", "5"})})

    namespace gpu
    {
        SCOPEONE_REGISTER_PROCESSING_MODULE_ON(
            GpuMedianBlurModule,
            "opencv",
            GPU,
            openClAvailable,
            QStringLiteral("opencv.median_blur"),
            QStringLiteral("Median Blur"),
            1,
            {choiceParameter("kernel_size", "Kernel size", 0, {"3", "5"})})
    }
}
