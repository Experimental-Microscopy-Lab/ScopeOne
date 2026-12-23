#include "internal/clesperanto/Clesperanto.h"

#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/FrameBufferUtils.h"

namespace scopeone::core::internal::clesperanto
{
    cle::Device::Pointer gpu()
    {
        static const cle::Device::Pointer device = []() -> cle::Device::Pointer
        {
            try
            {
                // Concurrent FFTs of the same size could read a partially written CLIc disk cache.
                cle::use_cache(false);
                auto& manager = cle::BackendManager::getInstance();
                manager.setBackend("opencl");
                const auto gpus = manager.getBackend().getDevices("gpu");
                return gpus.empty() ? nullptr : gpus.back();
            }
            catch (const std::exception&)
            {
                return nullptr;
            }
        }();
        return device;
    }

    bool gpuAvailable()
    {
        return gpu() != nullptr;
    }

    cle::Array::Pointer uploadFloat(const ImageFrame& frame)
    {
        cv::Mat pixels;
        frameMatView(frame).convertTo(pixels, CV_32F);
        return cle::Array::create(pixels.cols, pixels.rows, 1, 2, cle::dType::FLOAT, cle::mType::BUFFER,
                                  pixels.data, gpu());
    }

    cv::Mat download(const cle::Array::Pointer& array)
    {
        cv::Mat pixels(static_cast<int>(array->height()), static_cast<int>(array->width()), CV_32F);
        array->readTo(pixels.data);
        return pixels;
    }

    ImageFrame frameLike(const ImageFrame& reference, const cv::Mat& pixels)
    {
        QByteArray bytes(static_cast<qsizetype>(pixels.cols) * pixels.rows * reference.bytesPerPixel(),
                         Qt::Uninitialized);
        cv::Mat output(pixels.rows, pixels.cols, reference.isMono16() ? CV_16UC1 : CV_8UC1, bytes.data());
        pixels.convertTo(output, output.type());
        return makeFrameLike(reference, pixels.cols, pixels.rows, std::move(bytes));
    }

    namespace
    {
        [[maybe_unused]] const bool registered = addBuiltInProcessingProvider(
            {QStringLiteral("clesperanto"), QStringLiteral("clEsperanto"),
             []() { return gpuAvailable() ? QString() : QStringLiteral("No OpenCL GPU was found"); }});
    }
}
