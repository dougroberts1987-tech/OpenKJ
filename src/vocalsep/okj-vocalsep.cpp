/*
 * okj-vocalsep - AI vocal separation helper for OpenKJ
 *
 * Runs a UVR MDX-Net ONNX model over a stereo 44.1 kHz raw float32 (f32le,
 * interleaved) audio file and writes the model's primary stem (the
 * instrumental) in the same raw format.
 *
 *   okj-vocalsep --model FILE --nfft N --dimf F --in IN.f32 --out OUT.f32
 *                [--cpu] [--threads N]
 *
 * Progress is written to stdout as "PROGRESS <done> <total>" lines.
 * Exit code 0 on success.
 *
 * The signal processing mirrors the reference MDX implementation used by
 * Ultimate Vocal Remover / python-audio-separator:
 *   hop 1024, segment 256 frames, 25% overlap with Hann cross-fade.
 *
 * This program is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#define _USE_MATH_DEFINES
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <onnxruntime_cxx_api.h>
#ifdef OKJ_USE_DML
#include <dml_provider_factory.h>
#endif

#include "pocketfft_hdronly.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

constexpr int kHop = 1024;
constexpr int kDimT = 256;              // frames per segment
constexpr double kOverlap = 0.25;
constexpr float kNormPeak = 0.9f;

struct Args {
    std::string model;
    std::string in;
    std::string out;
    int nfft{0};
    int dimF{0};
    bool cpuOnly{false};
    int threads{0};
};

[[noreturn]] void usage() {
    std::cerr << "usage: okj-vocalsep --model FILE --nfft N --dimf F --in IN.f32 --out OUT.f32 [--cpu] [--threads N]\n";
    std::exit(2);
}

Args parseArgs(int argc, char **argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) usage();
            return argv[++i];
        };
        if (k == "--model") a.model = next();
        else if (k == "--in") a.in = next();
        else if (k == "--out") a.out = next();
        else if (k == "--nfft") a.nfft = std::stoi(next());
        else if (k == "--dimf") a.dimF = std::stoi(next());
        else if (k == "--threads") a.threads = std::stoi(next());
        else if (k == "--cpu") a.cpuOnly = true;
        else usage();
    }
    if (a.model.empty() || a.in.empty() || a.out.empty() || a.nfft <= 0 || a.dimF <= 0 || a.dimF > a.nfft / 2 + 1)
        usage();
    return a;
}

#ifdef _WIN32
std::wstring widen(const std::string &s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}
#endif

std::vector<float> readRaw(const std::string &path) {
#ifdef _WIN32
    std::ifstream f(widen(path), std::ios::binary | std::ios::ate);
#else
    std::ifstream f(path, std::ios::binary | std::ios::ate);
#endif
    if (!f) throw std::runtime_error("cannot open input " + path);
    auto size = static_cast<size_t>(f.tellg());
    f.seekg(0);
    std::vector<float> data(size / sizeof(float));
    f.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size() * sizeof(float)));
    return data;
}

void writeRaw(const std::string &path, const std::vector<float> &data) {
#ifdef _WIN32
    std::ofstream f(widen(path), std::ios::binary);
#else
    std::ofstream f(path, std::ios::binary);
#endif
    if (!f) throw std::runtime_error("cannot open output " + path);
    f.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size() * sizeof(float)));
    if (!f) throw std::runtime_error("write failed " + path);
}

// STFT / ISTFT matching torch.stft/istft(center=True, pad_mode='reflect', periodic hann)
class Stft {
public:
    Stft(int nfft, int dimF) : m_nfft(nfft), m_dimF(dimF), m_bins(nfft / 2 + 1), m_win(nfft) {
        for (int i = 0; i < nfft; ++i)
            m_win[i] = static_cast<float>(0.5 - 0.5 * std::cos(2.0 * M_PI * i / nfft));
    }

    // signal: [2][len], len == kHop*(kDimT-1). out: [4][dimF][kDimT]
    void forward(const std::vector<std::vector<float>> &sig, std::vector<float> &out) const {
        const int len = static_cast<int>(sig[0].size());
        const int pad = m_nfft / 2;
        out.assign(static_cast<size_t>(4) * m_dimF * kDimT, 0.0f);
        std::vector<float> padded(len + 2 * pad);
        std::vector<float> frame(m_nfft);
        std::vector<std::complex<float>> spec(m_bins);
        for (int c = 0; c < 2; ++c) {
            const auto &x = sig[c];
            for (int i = 0; i < len + 2 * pad; ++i) {
                int j = i - pad;
                if (j < 0) j = -j;                         // reflect (no edge repeat)
                if (j >= len) j = 2 * (len - 1) - j;
                padded[i] = x[j];
            }
            for (int t = 0; t < kDimT; ++t) {
                const float *src = padded.data() + static_cast<size_t>(t) * kHop;
                for (int k = 0; k < m_nfft; ++k) frame[k] = src[k] * m_win[k];
                pocketfft::r2c<float>({static_cast<size_t>(m_nfft)}, {sizeof(float)}, {sizeof(std::complex<float>)},
                                      0, true, frame.data(), spec.data(), 1.0f);
                float *re = out.data() + (static_cast<size_t>(c * 2 + 0) * m_dimF) * kDimT;
                float *im = out.data() + (static_cast<size_t>(c * 2 + 1) * m_dimF) * kDimT;
                for (int f = 0; f < m_dimF; ++f) {
                    re[static_cast<size_t>(f) * kDimT + t] = spec[f].real();
                    im[static_cast<size_t>(f) * kDimT + t] = spec[f].imag();
                }
            }
        }
    }

    // in: [4][dimF][kDimT] -> sig [2][kHop*(kDimT-1)]
    void inverse(const float *in, std::vector<std::vector<float>> &sig) const {
        const int outLen = kHop * (kDimT - 1);
        const int fullLen = m_nfft + kHop * (kDimT - 1);
        const int pad = m_nfft / 2;
        std::vector<float> acc(fullLen), wsum(fullLen);
        std::vector<std::complex<float>> spec(m_bins);
        std::vector<float> frame(m_nfft);
        sig.assign(2, std::vector<float>(outLen));
        for (int c = 0; c < 2; ++c) {
            std::fill(acc.begin(), acc.end(), 0.0f);
            std::fill(wsum.begin(), wsum.end(), 0.0f);
            const float *re = in + (static_cast<size_t>(c * 2 + 0) * m_dimF) * kDimT;
            const float *im = in + (static_cast<size_t>(c * 2 + 1) * m_dimF) * kDimT;
            for (int t = 0; t < kDimT; ++t) {
                for (int f = 0; f < m_bins; ++f) {
                    if (f < m_dimF)
                        spec[f] = {re[static_cast<size_t>(f) * kDimT + t], im[static_cast<size_t>(f) * kDimT + t]};
                    else
                        spec[f] = {0.0f, 0.0f};
                }
                pocketfft::c2r<float>({static_cast<size_t>(m_nfft)}, {sizeof(std::complex<float>)}, {sizeof(float)},
                                      0, false, spec.data(), frame.data(), 1.0f / static_cast<float>(m_nfft));
                float *dst = acc.data() + static_cast<size_t>(t) * kHop;
                float *ws = wsum.data() + static_cast<size_t>(t) * kHop;
                for (int k = 0; k < m_nfft; ++k) {
                    dst[k] += frame[k] * m_win[k];
                    ws[k] += m_win[k] * m_win[k];
                }
            }
            for (int i = 0; i < outLen; ++i) {
                float w = wsum[i + pad];
                sig[c][i] = w > 1e-11f ? acc[i + pad] / w : 0.0f;
            }
        }
    }

private:
    int m_nfft;
    int m_dimF;
    int m_bins;
    std::vector<float> m_win;
};

} // namespace

int main(int argc, char **argv) {
    Args args = parseArgs(argc, argv);
    try {
        // ---- load audio
        std::vector<float> inter = readRaw(args.in);
        const size_t n = inter.size() / 2;
        if (n == 0) throw std::runtime_error("input contains no audio");
        std::vector<std::vector<float>> mix(2, std::vector<float>(n));
        float peak = 0.0f;
        for (size_t i = 0; i < n; ++i) {
            mix[0][i] = inter[2 * i];
            mix[1][i] = inter[2 * i + 1];
            peak = std::max({peak, std::fabs(mix[0][i]), std::fabs(mix[1][i])});
        }
        inter.clear();
        inter.shrink_to_fit();
        float scale = (peak > kNormPeak) ? kNormPeak / peak : 1.0f;
        if (scale != 1.0f)
            for (auto &ch : mix)
                for (auto &v : ch) v *= scale;

        // ---- onnx session
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "okj-vocalsep");
        Ort::SessionOptions so;
        so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        if (args.threads > 0) so.SetIntraOpNumThreads(args.threads);
        bool usingGpu = false;
#ifdef OKJ_USE_DML
        if (!args.cpuOnly) {
            so.DisableMemPattern();
            so.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
            OrtStatus *st = OrtSessionOptionsAppendExecutionProvider_DML(so, 0);
            if (st == nullptr) usingGpu = true;
            else Ort::GetApi().ReleaseStatus(st);
        }
#endif
        std::unique_ptr<Ort::Session> session;
        auto makeSession = [&](Ort::SessionOptions &opts) {
#ifdef _WIN32
            std::wstring wm = widen(args.model);
            session = std::make_unique<Ort::Session>(env, wm.c_str(), opts);
#else
            session = std::make_unique<Ort::Session>(env, args.model.c_str(), opts);
#endif
        };
        try {
            makeSession(so);
        } catch (const Ort::Exception &e) {
            if (!usingGpu) throw;
            std::cerr << "GPU init failed (" << e.what() << "), falling back to CPU\n";
            Ort::SessionOptions cpuSo;
            cpuSo.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            if (args.threads > 0) cpuSo.SetIntraOpNumThreads(args.threads);
            usingGpu = false;
            makeSession(cpuSo);
        }
        std::cout << "DEVICE " << (usingGpu ? "gpu" : "cpu") << std::endl;

        Ort::AllocatorWithDefaultOptions alloc;
        auto inName = session->GetInputNameAllocated(0, alloc);
        auto outName = session->GetOutputNameAllocated(0, alloc);
        const char *inNames[] = {inName.get()};
        const char *outNames[] = {outName.get()};
        Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const std::array<int64_t, 4> shape{1, 4, args.dimF, kDimT};

        // ---- demix
        Stft stft(args.nfft, args.dimF);
        const int trim = args.nfft / 2;
        const int chunk = kHop * (kDimT - 1);
        const int gen = chunk - 2 * trim;
        const size_t padEnd = static_cast<size_t>(gen + trim) - (n % static_cast<size_t>(gen));
        const size_t total = trim + n + padEnd;
        const int step = static_cast<int>((1.0 - kOverlap) * chunk);

        std::vector<std::vector<float>> mixture(2, std::vector<float>(total, 0.0f));
        for (int c = 0; c < 2; ++c)
            std::copy(mix[c].begin(), mix[c].end(), mixture[c].begin() + trim);
        mix.clear();

        std::vector<std::vector<float>> result(2, std::vector<float>(total, 0.0f));
        std::vector<float> divider(total, 0.0f);

        const size_t nChunks = (total + step - 1) / step;
        std::vector<std::vector<float>> part(2, std::vector<float>(chunk));
        std::vector<float> spec;
        std::vector<std::vector<float>> wave;
        std::vector<float> window;
        size_t done = 0;
        std::cout << "PROGRESS 0 " << nChunks << std::endl;
        for (size_t start = 0; start < total; start += step) {
            size_t end = std::min(start + static_cast<size_t>(chunk), total);
            size_t actual = end - start;
            window.resize(actual);
            for (size_t k = 0; k < actual; ++k)
                window[k] = actual > 1 ? static_cast<float>(0.5 - 0.5 * std::cos(2.0 * M_PI * k / (actual - 1))) : 1.0f;
            for (int c = 0; c < 2; ++c) {
                std::fill(part[c].begin(), part[c].end(), 0.0f);
                std::copy(mixture[c].begin() + start, mixture[c].begin() + end, part[c].begin());
            }
            stft.forward(part, spec);
            // zero the lowest 3 frequency bins
            for (int ch = 0; ch < 4; ++ch)
                for (int f = 0; f < 3; ++f)
                    std::fill_n(spec.data() + (static_cast<size_t>(ch) * args.dimF + f) * kDimT, kDimT, 0.0f);

            Ort::Value input = Ort::Value::CreateTensor<float>(memInfo, spec.data(), spec.size(), shape.data(), shape.size());
            auto outputs = session->Run(Ort::RunOptions{nullptr}, inNames, &input, 1, outNames, 1);
            const float *pred = outputs[0].GetTensorData<float>();
            stft.inverse(pred, wave);
            for (int c = 0; c < 2; ++c)
                for (size_t k = 0; k < actual; ++k)
                    result[c][start + k] += wave[c][k] * window[k];
            for (size_t k = 0; k < actual; ++k) divider[start + k] += window[k];
            ++done;
            std::cout << "PROGRESS " << done << " " << nChunks << std::endl;
        }

        // ---- output
        std::vector<float> out(n * 2);
        const float inv = 1.0f / scale;
        for (size_t i = 0; i < n; ++i) {
            float d = divider[i + trim];
            for (int c = 0; c < 2; ++c) {
                float v = d > 1e-8f ? result[c][i + trim] / d : 0.0f;
                out[2 * i + c] = v * inv;
            }
        }
        writeRaw(args.out, out);
        std::cout << "DONE" << std::endl;
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "ERROR " << e.what() << std::endl;
        std::cout << "ERROR " << e.what() << std::endl;
        return 1;
    }
}
