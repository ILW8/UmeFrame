// The hand tracking network (UmeTrack / Meta's DPE), either whole in ONNX Runtime or split (umetrack_backbone):
// its image backbone, the convolutions that read each 96x96 crop and ~96% of the work, in ncnn, and the rest (the
// "head", tools/umetrack/split_backbone.py) in ONNX Runtime. ncnn runs the backbone ~1.6x (fp16) to ~2x (int8)
// faster on the Frame's cores than ONNX Runtime's int8 kernels (2026-12-06, both hands: 18.6 ms ONNX Runtime int8,
// 14.8 ms ncnn fp16, 11.8 ms ncnn int8 on cpu2-4).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "backends/ort_session.h"

namespace fht {

// The backbone in ncnn, shared by the 1-view and 2-view networks (same weights). Safe to run from several threads.
class Backbone {
public:
    enum class Precision { Fp32, Fp16, Int8 };
    Backbone();
    ~Backbone();
    // `files`: path without ".ncnn.param" / ".ncnn.bin". `threads`: crops run side by side on this many threads.
    bool load(const std::string& files, Precision precision, int threads, std::string& error);
    // `n` crops of h x w floats, one after another -> features {n, C, H, W}.
    bool run(const float* crops, int n, int h, int w, Tensor& features, std::string& error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class HandNet {
public:
    // The whole network in ONNX Runtime.
    bool load(const std::string& path, int threads, std::string& error) {
        backbone_.reset();
        return session_.load(path, threads, error);
    }
    // Split: `head_path` is the network without its backbone, which then runs in `backbone`.
    bool load_split(std::shared_ptr<Backbone> backbone, const std::string& head_path, int threads, std::string& error);
    // Same as OrtSession::run on the whole network ("images" is {hands, views, h, w}).
    bool run(const std::vector<Tensor*>& inputs, std::vector<Tensor*>& outputs, std::string& error);
    bool has_output(const std::string& name) const { return session_.has_output(name); }
    std::vector<int64_t> input_shape(const std::string& name) const { return session_.input_shape(name); }
    bool split() const { return backbone_ != nullptr; }

private:
    OrtSession session_;  // the whole network, or its head
    std::shared_ptr<Backbone> backbone_;
    Tensor features_{"backbone_features", {}, {}};
};

}  // namespace fht
