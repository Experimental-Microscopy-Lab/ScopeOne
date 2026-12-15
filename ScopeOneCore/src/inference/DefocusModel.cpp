#include "internal/DefocusModel.h"

#include "internal/FrameBufferUtils.h"
#include "internal/inference/OnnxSession.h"

#include <opencv2/core.hpp>

#include <memory>
#include <stdexcept>

namespace scopeone::core::internal
{
    namespace
    {
        // An ONNX model with one input [1, 2, height, width] of float32: the frame and the frame stepUm
        // higher, each divided by its mean, and one output whose first value is the defocus in um
        DefocusModel loadOnnx(const QString& path)
        {
            const auto session = std::make_shared<inference::OnnxSession>(path.toStdString());
            return [session](const ImageFrame& frame, const ImageFrame& higherFrame)
            {
                if (frame.width != higherFrame.width || frame.height != higherFrame.height)
                {
                    throw std::runtime_error("The two frames differ in size");
                }
                inference::FloatTensor input;
                input.shape = {1, 2, frame.height, frame.width};
                input.values.resize(static_cast<std::size_t>(2) * frame.width * frame.height);
                for (int index = 0; index < 2; ++index)
                {
                    cv::Mat image;
                    frameMatView(index == 0 ? frame : higherFrame).convertTo(image, CV_32F);
                    image /= cv::mean(image)[0];
                    cv::Mat plane(frame.height, frame.width, CV_32F,
                                  input.values.data() + static_cast<std::size_t>(index) * frame.width * frame.height);
                    image.copyTo(plane);
                }
                const std::vector<inference::FloatTensor> output = session->run({input});
                if (output.empty() || output.front().values.empty())
                {
                    throw std::runtime_error("The model gave no defocus");
                }
                return static_cast<double>(output.front().values.front());
            };
        }

        [[maybe_unused]] const bool registered = (defocusModelLoader() = loadOnnx, true);
    }
}
