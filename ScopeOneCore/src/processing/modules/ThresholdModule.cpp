#include "scopeone/ProcessingTypes.h"

#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/processing/ProcessingParameters.h"
#include "internal/FrameBufferUtils.h"

#include <utility>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace scopeone::core::internal
{
    // Turns a mono frame into a mask, 255 on the objects and 0 elsewhere. The level is fixed or
    // found by Otsu's method on each frame.
    class ThresholdModule : public ProcessingModule
    {
    public:
        QString id() const override { return QStringLiteral("opencv.threshold"); }
        QString name() const override { return "Threshold"; }
        QVariantMap parameters() const override;
        void setParameters(const QVariantMap& params) override;
        std::unique_ptr<ProcessingModule> createRuntime() const override;
        ProcessingResult process(const ImageFrame& frame, int processingBitDepth) override;

    private:
        enum Method { Fixed = 0, Otsu = 1 };
        enum Objects { Bright = 0, Dark = 1 };

        int m_method{Otsu};
        int m_level{128};
        int m_objects{Bright};
    };
}

namespace scopeone::core::internal
{
    std::unique_ptr<ProcessingModule> ThresholdModule::createRuntime() const
    {
        auto module = std::make_unique<ThresholdModule>();
        module->setParameters(parameters());
        return module;
    }

    ProcessingResult ThresholdModule::process(const ImageFrame& frame, int processingBitDepth)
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

            const cv::Mat src = frameMatView(workingFrame);
            const int type = (m_objects == Bright ? cv::THRESH_BINARY : cv::THRESH_BINARY_INV)
                             | (m_method == Otsu ? cv::THRESH_OTSU : 0);
            // In 8-bit mode the frame is scaled down, so the level, given in input frame units, is scaled the same way.
            int level = m_level;
            if (frame.isMono16() && workingFrame.isMono8())
            {
                level = mono8ValueFrom16(m_level, frame.bitsPerSample);
            }
            cv::Mat binary;
            cv::threshold(src, binary, level, 255, type);
            cv::Mat mask;
            binary.convertTo(mask, CV_8U);

            QByteArray bytes = copyMatBytes(mask);
            if (bytes.isEmpty())
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Failed to allocate threshold output"));
            }
            ImageFrame out = makeMono8Frame(workingFrame.cameraId, mask.cols, mask.rows, std::move(bytes));
            copyFrameMetadata(workingFrame, out);
            return {out, {}};
        }
        catch (const std::exception& e)
        {
            return ProcessingResult(ImageFrame{}, QString("Threshold failed: %1").arg(e.what()));
        }
    }

    QVariantMap ThresholdModule::parameters() const
    {
        QVariantMap params;
        params["method"] = m_method;
        params["level"] = m_level;
        params["objects"] = m_objects;
        return params;
    }

    void ThresholdModule::setParameters(const QVariantMap& params)
    {
        if (params.contains("method"))
        {
            m_method = params.value("method").toInt() == Fixed ? Fixed : Otsu;
        }
        if (params.contains("level"))
        {
            m_level = qBound(0, params.value("level").toInt(), 65535);
        }
        if (params.contains("objects"))
        {
            m_objects = params.value("objects").toInt() == Dark ? Dark : Bright;
        }
    }
} // namespace scopeone::core::internal

namespace scopeone::core::internal
{
    SCOPEONE_REGISTER_PROCESSING_MODULE(
        ThresholdModule,
        "opencv",
        QStringLiteral("opencv.threshold"),
        QStringLiteral("Threshold"),
        1,
        {choiceParameter("method", "Method", 1, {"Fixed", "Otsu"}),
         shownWhen(integerParameter("level", "Level", 128, 0, 65535), "method", {0}),
         choiceParameter("objects", "Objects", 0, {"Bright", "Dark"})})
}
