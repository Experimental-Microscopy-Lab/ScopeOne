#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace scopeone::core::internal::inference
{
    enum class ExecutionProvider
    {
        Cpu,
        Cuda
    };

    enum class TensorElementType
    {
        Unknown,
        Float32,
        UInt8,
        Int8,
        UInt16,
        Int16,
        Int32,
        Int64,
        String,
        Boolean,
        Float16,
        Float64,
        UInt32,
        UInt64,
        Complex64,
        Complex128,
        BFloat16
    };

    struct TensorInfo
    {
        std::string name;
        TensorElementType elementType{TensorElementType::Unknown};
        std::vector<std::int64_t> shape;
    };

    struct FloatTensor
    {
        std::vector<std::int64_t> shape;
        std::vector<float> values;
    };

    struct SessionOptions
    {
        ExecutionProvider provider{ExecutionProvider::Cpu};
        int deviceId{0};
    };

    // Whether the ONNX Runtime package has the CUDA provider; the CPU package has none
    bool cudaProviderAvailable();

    class OnnxSession
    {
    public:
        OnnxSession(const std::filesystem::path& modelPath, const SessionOptions& options = {});
        ~OnnxSession();

        OnnxSession(const OnnxSession&) = delete;
        OnnxSession& operator=(const OnnxSession&) = delete;
        OnnxSession(OnnxSession&&) noexcept;
        OnnxSession& operator=(OnnxSession&&) noexcept;

        const std::vector<TensorInfo>& inputs() const;
        const std::vector<TensorInfo>& outputs() const;
        std::vector<FloatTensor> run(const std::vector<FloatTensor>& inputs);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
