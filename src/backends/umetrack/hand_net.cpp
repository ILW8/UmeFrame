#include "backends/umetrack/hand_net.h"

#include <algorithm>
#include <cstring>
#include <future>

#ifdef FHT_WITH_NCNN
#include <ncnn/net.h>
#endif

namespace fht {

#ifdef FHT_WITH_NCNN
struct Backbone::Impl {
    ncnn::Net net;
    int threads = 1;
    int in = 0, out = 0;  // blob indices
};

Backbone::Backbone() : impl_(std::make_unique<Impl>()) {}
Backbone::~Backbone() = default;

bool Backbone::load(const std::string& files, Precision precision, int threads, std::string& error) {
    ncnn::Option& o = impl_->net.opt;
    o.num_threads = 1;  // each crop on one thread; crops run side by side (run())
    o.lightmode = true;
    o.use_vulkan_compute = false;
    bool half = precision != Precision::Fp32;  // int8 too: what isn't int8 runs in fp16 (ncnn's default)
    o.use_fp16_packed = o.use_fp16_storage = o.use_fp16_arithmetic = half;
    o.use_bf16_storage = false;
    o.use_int8_inference = precision == Precision::Int8;
    if (impl_->net.load_param((files + ".ncnn.param").c_str()) != 0 ||
        impl_->net.load_model((files + ".ncnn.bin").c_str()) != 0) {
        error = files + ".ncnn.param/.bin didn't load";
        return false;
    }
    const std::vector<int>& ins = impl_->net.input_indexes();
    const std::vector<int>& outs = impl_->net.output_indexes();
    if (ins.size() != 1 || outs.size() != 1) {
        error = files + ".ncnn.param: expected one input and one output";
        return false;
    }
    impl_->in = ins[0];
    impl_->out = outs[0];
    impl_->threads = std::max(1, threads);
    return true;
}

bool Backbone::run(const float* crops, int n, int h, int w, Tensor& features, std::string& error) {
    std::vector<ncnn::Mat> out(static_cast<size_t>(n));
    auto one = [&](int k) {
        // ncnn reads the crop in place (it only reads its input).
        ncnn::Mat in(w, h, 1, const_cast<float*>(crops + static_cast<size_t>(k) * h * w));
        ncnn::Extractor ex = impl_->net.create_extractor();
        return ex.input(impl_->in, in) == 0 && ex.extract(impl_->out, out[k]) == 0;
    };
    // Crops in `threads` groups side by side, this thread taking the first group.
    int groups = std::min(impl_->threads, n);
    auto group = [&](int g) {
        bool ok = true;
        for (int k = g; k < n; k += groups) ok = one(k) && ok;
        return ok;
    };
    std::vector<std::future<bool>> others;
    for (int g = 1; g < groups; ++g) others.push_back(std::async(std::launch::async, group, g));
    bool ok = group(0);
    for (auto& f : others) ok = f.get() && ok;
    if (!ok || out.empty() || out[0].dims != 3) {
        error = "backbone failed";
        return false;
    }
    const int c = out[0].c, oh = out[0].h, ow = out[0].w;
    features.shape = {n, c, oh, ow};
    features.data.resize(static_cast<size_t>(n) * c * oh * ow);
    float* dst = features.data.data();
    for (int k = 0; k < n; ++k)
        for (int q = 0; q < c; ++q) {
            std::memcpy(dst, static_cast<const float*>(out[k].channel(q)), sizeof(float) * oh * ow);
            dst += oh * ow;
        }
    return true;
}
#else
struct Backbone::Impl {};
Backbone::Backbone() = default;
Backbone::~Backbone() = default;
bool Backbone::load(const std::string&, Precision, int, std::string& error) {
    error = "this build has no ncnn (frame_install.sh builds it: installer/build_ncnn.sh)";
    return false;
}
bool Backbone::run(const float*, int, int, int, Tensor&, std::string& error) {
    error = "no ncnn";
    return false;
}
#endif

bool HandNet::load_split(std::shared_ptr<Backbone> backbone, const std::string& head_path, int threads,
                         std::string& error) {
    if (!session_.load(head_path, threads, error)) return false;
    backbone_ = std::move(backbone);
    return true;
}

bool HandNet::run(const std::vector<Tensor*>& inputs, std::vector<Tensor*>& outputs, std::string& error) {
    if (!backbone_) return session_.run(inputs, outputs, error);
    const Tensor* images = nullptr;
    for (const Tensor* t : inputs)
        if (t->name == "images") images = t;
    if (!images || images->shape.size() != 4) {
        error = "no images input";
        return false;
    }
    const int n = static_cast<int>(images->shape[0] * images->shape[1]);
    if (!backbone_->run(images->data.data(), n, static_cast<int>(images->shape[2]), static_cast<int>(images->shape[3]),
                        features_, error))
        return false;
    std::vector<Tensor*> with = inputs;
    with.push_back(&features_);
    return session_.run(with, outputs, error);
}

}  // namespace fht
