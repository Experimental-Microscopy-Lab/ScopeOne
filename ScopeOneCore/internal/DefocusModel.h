#pragma once

#include "scopeone/ImageFrame.h"

#include <QString>
#include <functional>

namespace scopeone::core::internal
{
    // Tells the defocus z - z_focus, in micrometers, of a frame from it and a frame taken stepUm
    // higher. The two frames break the symmetry of defocus, which one frame cannot tell apart.
    using DefocusModel = std::function<double(const ImageFrame& frame, const ImageFrame& higherFrame)>;

    // Loads a model from a file. Set by the ONNX inference sources, which Core builds only with ONNX
    // Runtime; empty otherwise, and the learned autofocus is then not offered.
    using DefocusModelLoader = std::function<DefocusModel(const QString& path)>;
    DefocusModelLoader& defocusModelLoader();
}
