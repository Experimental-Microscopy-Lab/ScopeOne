#pragma once

#include "scopeone/ImageFrame.h"

#include <cle.hpp>
#include <opencv2/core.hpp>

namespace scopeone::core::internal::clesperanto
{
    // The OpenCL GPU clEsperanto runs on, null when the computer has none
    cle::Device::Pointer gpu();
    bool gpuAvailable();

    // The pixels of a mono frame on the GPU as 32-bit floats
    cle::Array::Pointer uploadFloat(const ImageFrame& frame);

    // The pixels of a 2D array in a matrix of the matching OpenCV type
    cv::Mat download(const cle::Array::Pointer& array);

    // A frame like reference with the pixels converted to its type, out of range values clipped
    ImageFrame frameLike(const ImageFrame& reference, const cv::Mat& pixels);
}
