#include "internal/cuda/CudaDevice.h"

#include "internal/processing/ProcessingModuleRegistry.h"

#include <cuda_runtime.h>

namespace scopeone::core::internal::cuda
{
    bool isCudaDeviceAvailable()
    {
        return cudaDeviceCount() > 0;
    }

    int cudaDeviceCount()
    {
        int count = 0;
        return cudaGetDeviceCount(&count) == cudaSuccess ? count : 0;
    }

    namespace
    {
        QString unavailableReason()
        {
            return isCudaDeviceAvailable() ? QString() : QStringLiteral("No CUDA device");
        }
    }

    // ScopeOne's own CUDA kernels
    SCOPEONE_REGISTER_PROCESSING_PROVIDER("cuda", "CUDA", unavailableReason)
}
