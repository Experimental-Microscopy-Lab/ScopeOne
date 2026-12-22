#include "scopeone/ProcessingTypes.h"

#include "internal/processing/ProcessingModuleRegistry.h"
#include "internal/processing/ProcessingParameters.h"
#include "internal/FrameBufferUtils.h"
#include "internal/clesperanto/Clesperanto.h"

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

namespace scopeone::core::internal::clesperanto
{
    // Richardson-Lucy deconvolution of clEsperanto with the PSF read from an image file, measured
    // from beads or computed. The PSF is scaled to a sum of one, so the deconvolution keeps the
    // total intensity of the frame.
    class DeconvolveModule : public ProcessingModule
    {
    public:
        QString id() const override { return QStringLiteral("clesperanto.deconvolve"); }

        QString name() const override { return QStringLiteral("Deconvolution"); }

        QVariantMap parameters() const override
        {
            return {{QStringLiteral("psf"), m_psfPath},
                    {QStringLiteral("iterations"), m_iterations},
                    {QStringLiteral("regularization"), m_regularization}};
        }

        void setParameters(const QVariantMap& parameters) override
        {
            if (parameters.contains(QStringLiteral("psf"))
                && parameters.value(QStringLiteral("psf")).toString() != m_psfPath)
            {
                m_psfPath = parameters.value(QStringLiteral("psf")).toString();
                m_psf.release();
                m_devicePsf.reset();
            }
            if (parameters.contains(QStringLiteral("iterations")))
            {
                m_iterations = parameters.value(QStringLiteral("iterations")).toInt();
            }
            if (parameters.contains(QStringLiteral("regularization")))
            {
                m_regularization = parameters.value(QStringLiteral("regularization")).toDouble();
            }
        }

        std::unique_ptr<ProcessingModule> createRuntime() const override
        {
            auto module = std::make_unique<DeconvolveModule>();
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
            if (m_psf.empty())
            {
                if (m_psfPath.isEmpty())
                {
                    return ProcessingResult(ImageFrame{}, QStringLiteral("Choose a PSF image"));
                }
                const cv::Mat psf = cv::imread(m_psfPath.toStdString(), cv::IMREAD_ANYDEPTH | cv::IMREAD_GRAYSCALE);
                if (psf.empty())
                {
                    return ProcessingResult(ImageFrame{}, QStringLiteral("Cannot read the PSF image %1").arg(m_psfPath));
                }
                psf.convertTo(m_psf, CV_32F);
                m_psf /= cv::sum(m_psf)[0];
            }
            const int width = workingFrame.width;
            const int height = workingFrame.height;
            if (m_psf.cols > width || m_psf.rows > height)
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("The PSF is larger than the frame"));
            }
            try
            {
                // CLIc pads the frame and the PSF itself to a size its FFT handles fast, but it
                // centres the PSF one pixel off, so the result moved by one or two pixels,
                // depending on the padding. Padding both here, with the PSF centre where CLIc's
                // shift brings it to the origin, keeps every pixel in place.
                // A fast FFT size alone left opposite edges adjacent in the circular convolution.
                const int left = m_psf.cols / 2;
                const int top = m_psf.rows / 2;
                const auto size = cle::fft::smooth_shape({static_cast<size_t>(width + 2 * left),
                                                         static_cast<size_t>(height + 2 * top), 1});
                const int paddedWidth = static_cast<int>(size[0]);
                const int paddedHeight = static_cast<int>(size[1]);
                if (!m_devicePsf || m_devicePsf->width() != size[0] || m_devicePsf->height() != size[1])
                {
                    cv::Mat placed = cv::Mat::zeros(paddedHeight, paddedWidth, CV_32F);
                    const int centreX = paddedWidth - paddedWidth / 2 + 1;
                    const int centreY = paddedHeight - paddedHeight / 2 + 1;
                    for (int y = 0; y < m_psf.rows; ++y)
                    {
                        const int row = (y - m_psf.rows / 2 + centreY) % paddedHeight;
                        for (int x = 0; x < m_psf.cols; ++x)
                        {
                            placed.at<float>(row, (x - m_psf.cols / 2 + centreX) % paddedWidth) = m_psf.at<float>(y, x);
                        }
                    }
                    m_devicePsf = cle::Array::create(size[0], size[1], 1, 2, cle::dType::FLOAT, cle::mType::BUFFER,
                                                     placed.data, gpu());
                }

                cv::Mat source;
                frameMatView(workingFrame).convertTo(source, CV_32F);
                cv::Mat padded;
                cv::copyMakeBorder(source, padded, top, paddedHeight - height - top,
                                   left, paddedWidth - width - left,
                                   cv::BORDER_REFLECT);
                const auto input = cle::Array::create(size[0], size[1], 1, 2, cle::dType::FLOAT,
                                                      cle::mType::BUFFER, padded.data, gpu());
                const auto result = cle::fft::deconvolve_func(gpu(), input, m_devicePsf, nullptr, nullptr,
                                                              m_iterations, static_cast<float>(m_regularization));
                cv::Mat deconvolved(paddedHeight, paddedWidth, CV_32F);
                result->readTo(deconvolved.data);

                return {frameLike(workingFrame, deconvolved(cv::Rect(left, top, width, height))), {}};
            }
            catch (const std::exception& e)
            {
                return ProcessingResult(ImageFrame{}, QStringLiteral("Deconvolution failed: %1").arg(e.what()));
            }
        }

    private:
        QString m_psfPath;
        int m_iterations{20};
        double m_regularization{0.0};
        cv::Mat m_psf;
        // The PSF padded to the size of the last frame, on the GPU
        cle::Array::Pointer m_devicePsf;
    };

    namespace
    {
        ProcessingModuleDescriptor describe()
        {
            ProcessingParameterDescriptor psf{QStringLiteral("psf"), QStringLiteral("PSF"),
                                              ProcessingParameterType::FilePath, QString{}};
            psf.fileFilter = QStringLiteral("Images (*.tif *.tiff *.png)");
            return {QStringLiteral("clesperanto.deconvolve"),
                    QStringLiteral("Deconvolution"),
                    1,
                    {psf,
                     integerParameter("iterations", "Iterations", 20, 1, 1000),
                     realParameter("regularization", "Regularization", 0.0, 0.0, 1.0, 0.001, 4)}};
        }

        [[maybe_unused]] const bool registered = addBuiltInProcessingModule(
            {QStringLiteral("clesperanto"), ProcessingDevice::GPU, gpuAvailable, describe,
             []() -> std::unique_ptr<ProcessingModule> { return std::make_unique<DeconvolveModule>(); }});
    }
}
