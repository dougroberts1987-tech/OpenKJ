/*
 * okj-align - word-level lyric timing for OpenKJ "Auto-Create New Song"
 *
 * Aligns known lyrics to an isolated vocal track with a character CTC model
 * (Meta Omnilingual ASR 300M CTC, ONNX export published by sherpa-onnx) and
 * writes start/end times for every word.
 *
 *   okj-align --model model.onnx --tokens tokens.txt --audio vocals16k.f32
 *             --lyrics lyrics.txt --out words.txt [--cpu] [--threads N]
 *
 * audio:  mono float32 little-endian, 16 kHz
 * lyrics: UTF-8 text, one record per line:
 *            L<TAB>start_seconds_or_-1
 *            W<TAB>normalized_word          (lower case)
 * out:    one line per word, in input order:
 *            W<TAB>start<TAB>end<TAB>confidence(0 = guessed)
 *
 * Strategy: one global CTC forced alignment of the whole lyric text. When
 * line start times are known (LRC lyrics), they are used to estimate the
 * offset between the lyric timing and this recording and to repair lines
 * whose alignment landed far from where they belong.
 *
 * This program is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <onnxruntime_cxx_api.h>
#ifdef OKJ_USE_DML
#include <dml_provider_factory.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

constexpr int kRate = 16000;
constexpr double kChunkSec = 30.0;
constexpr double kPadSec = 2.0;
constexpr int kBlank = 0;

struct Args {
    std::string model, tokens, audio, lyrics, out;
    bool cpuOnly{false};
    int threads{0};
};

[[noreturn]] void usage() {
    std::cerr << "usage: okj-align --model M --tokens T --audio A.f32 --lyrics L.txt --out O.txt [--cpu] [--threads N]\n";
    std::exit(2);
}

#ifdef _WIN32
std::wstring widen(const std::string &s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}
#define OPEN_PATH(p) widen(p)
#else
#define OPEN_PATH(p) (p)
#endif

std::vector<uint32_t> utf8Decode(const std::string &s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp;
        size_t len;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c >> 5) == 6) { cp = c & 0x1F; len = 2; }
        else if ((c >> 4) == 14) { cp = c & 0x0F; len = 3; }
        else if ((c >> 3) == 30) { cp = c & 0x07; len = 4; }
        else { ++i; continue; }
        if (i + len > s.size()) break;
        for (size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(cp);
        i += len;
    }
    return out;
}

struct Word {
    int line{0};
    std::vector<int> tokens; // model token ids
    double start{-1}, end{-1};
    double conf{0};
};

struct Line {
    double lrcStart{-1};
    int firstWord{0}, lastWord{-1};
};

// Emission log-probabilities, kept only for the tokens the lyrics use.
struct Emissions {
    std::vector<int> cols;              // model token id per column (col 0 = blank)
    std::unordered_map<int, int> colOf; // model token id -> column
    std::vector<float> lp;              // [frames][cols]
    std::vector<double> time;           // frame -> seconds
    size_t frames() const { return time.size(); }
    float at(size_t f, int col) const { return lp[f * cols.size() + static_cast<size_t>(col)]; }
};

Emissions computeEmissions(Ort::Session &session, const std::vector<float> &audio, const std::vector<int> &usedTokens) {
    Emissions em;
    em.cols.push_back(kBlank);
    em.colOf[kBlank] = 0;
    for (int t : usedTokens)
        if (!em.colOf.count(t)) {
            em.colOf[t] = static_cast<int>(em.cols.size());
            em.cols.push_back(t);
        }

    Ort::AllocatorWithDefaultOptions alloc;
    auto inName = session.GetInputNameAllocated(0, alloc);
    auto outName = session.GetOutputNameAllocated(0, alloc);
    const char *inNames[] = {inName.get()};
    const char *outNames[] = {outName.get()};
    Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

    const size_t n = audio.size();
    const size_t chunk = static_cast<size_t>(kChunkSec * kRate);
    const size_t pad = static_cast<size_t>(kPadSec * kRate);
    const size_t nChunks = (n + chunk - 1) / chunk;
    std::cout << "PROGRESS 0 " << nChunks << std::endl;
    for (size_t c = 0; c < nChunks; ++c) {
        const size_t keepA = c * chunk, keepB = std::min(n, keepA + chunk);
        const size_t a = keepA > pad ? keepA - pad : 0;
        const size_t b = std::min(n, keepB + pad);
        std::vector<float> x(audio.begin() + static_cast<std::ptrdiff_t>(a), audio.begin() + static_cast<std::ptrdiff_t>(b));
        if (x.size() < 3200) x.resize(3200, 0.0f);
        double mean = 0, var = 0;
        for (float v : x) mean += v;
        mean /= static_cast<double>(x.size());
        for (float v : x) var += (v - mean) * (v - mean);
        var /= static_cast<double>(x.size());
        const double inv = 1.0 / std::sqrt(var + 1e-7);
        for (auto &v : x) v = static_cast<float>((v - mean) * inv);
        std::array<int64_t, 2> shape{1, static_cast<int64_t>(x.size())};
        Ort::Value in = Ort::Value::CreateTensor<float>(mem, x.data(), x.size(), shape.data(), shape.size());
        auto out = session.Run(Ort::RunOptions{nullptr}, inNames, &in, 1, outNames, 1);
        auto shp = out[0].GetTensorTypeAndShapeInfo().GetShape();
        const size_t T = static_cast<size_t>(shp[1]);
        const size_t V = static_cast<size_t>(shp[2]);
        const float *lg = out[0].GetTensorData<float>();
        const double secPerFrame = (static_cast<double>(x.size()) / kRate) / static_cast<double>(T);
        for (size_t t = 0; t < T; ++t) {
            const double tm = static_cast<double>(a) / kRate + (t + 0.5) * secPerFrame;
            if (tm < static_cast<double>(keepA) / kRate || tm >= static_cast<double>(keepB) / kRate)
                continue;
            const float *row = lg + t * V;
            const float mx = *std::max_element(row, row + V);
            double sum = 0;
            for (size_t v = 0; v < V; ++v) sum += std::exp(static_cast<double>(row[v] - mx));
            const float lse = mx + static_cast<float>(std::log(sum));
            for (int tok : em.cols) em.lp.push_back(row[tok] - lse);
            em.time.push_back(tm);
        }
        std::cout << "PROGRESS " << (c + 1) << " " << nChunks << std::endl;
    }
    return em;
}

// CTC Viterbi forced alignment of words [w0, w1] over frames [f0, f1).
// Returns the mean log-probability per frame (higher is better).
double forceAlign(const Emissions &em, size_t f0, size_t f1, std::vector<Word> &words, int w0, int w1, int spaceCol) {
    std::vector<int> seq, owner;
    for (int w = w0; w <= w1; ++w) {
        if (words[w].tokens.empty()) continue;
        if (!seq.empty() && spaceCol > 0) { seq.push_back(spaceCol); owner.push_back(-1); }
        for (int t : words[w].tokens) { seq.push_back(em.colOf.at(t)); owner.push_back(w); }
    }
    for (int w = w0; w <= w1; ++w) { words[w].start = -1; words[w].end = -1; }
    if (seq.empty() || f1 <= f0) return -1e9;
    const size_t T = f1 - f0;
    const size_t L = 2 * seq.size() + 1;
    if (T < seq.size() + 1) return -1e9;
    std::vector<int> ext(L, 0);
    for (size_t i = 0; i < seq.size(); ++i) ext[2 * i + 1] = seq[i];
    const double NEG = -1e30;
    std::vector<double> prev(L, NEG), cur(L, NEG);
    std::vector<uint8_t> bp(T * L, 0);
    prev[0] = em.at(f0, ext[0]);
    prev[1] = em.at(f0, ext[1]);
    for (size_t t = 1; t < T; ++t) {
        const size_t f = f0 + t;
        uint8_t *bpt = bp.data() + t * L;
        for (size_t s = 0; s < L; ++s) {
            double best = prev[s];
            uint8_t b = 0;
            if (s > 0 && prev[s - 1] > best) { best = prev[s - 1]; b = 1; }
            if (s > 1 && ext[s] != 0 && ext[s] != ext[s - 2] && prev[s - 2] > best) { best = prev[s - 2]; b = 2; }
            cur[s] = best <= NEG ? NEG : best + em.at(f, ext[s]);
            bpt[s] = b;
        }
        std::swap(prev, cur);
    }
    size_t s = (prev[L - 1] >= prev[L - 2]) ? L - 1 : L - 2;
    const double score = prev[s];
    if (score <= NEG / 2) return -1e9;
    std::vector<size_t> path(T);
    for (size_t t = T; t-- > 0;) {
        path[t] = s;
        if (t > 0) s -= bp[t * L + s];
    }
    for (size_t t = 0; t < T; ++t) {
        const size_t st = path[t];
        if (st % 2 == 1) {
            const int w = owner[(st - 1) / 2];
            if (w >= 0) {
                const double tm = em.time[f0 + t];
                if (words[w].start < 0) words[w].start = tm - 0.01;
                words[w].end = tm + 0.01;
            }
        }
    }
    return score / static_cast<double>(T);
}

size_t frameAt(const Emissions &em, double sec) {
    return static_cast<size_t>(std::lower_bound(em.time.begin(), em.time.end(), sec) - em.time.begin());
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto next = [&]() -> std::string { if (i + 1 >= argc) usage(); return argv[++i]; };
        if (k == "--model") a.model = next();
        else if (k == "--tokens") a.tokens = next();
        else if (k == "--audio") a.audio = next();
        else if (k == "--lyrics") a.lyrics = next();
        else if (k == "--out") a.out = next();
        else if (k == "--threads") a.threads = std::stoi(next());
        else if (k == "--cpu") a.cpuOnly = true;
        else usage();
    }
    if (a.model.empty() || a.tokens.empty() || a.audio.empty() || a.lyrics.empty() || a.out.empty()) usage();

    try {
        // ---- vocabulary: one character per token
        std::unordered_map<uint32_t, int> vocab;
        {
            std::ifstream f(OPEN_PATH(a.tokens));
            if (!f) throw std::runtime_error("cannot open tokens");
            std::string line;
            while (std::getline(f, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                const auto sp = line.rfind(' ');
                if (sp == std::string::npos) continue;
                const std::string tok = line.substr(0, sp);
                const int id = std::stoi(line.substr(sp + 1));
                const auto cps = utf8Decode(tok);
                if (tok.empty()) vocab[0x20] = id;
                else if (cps.size() == 1) vocab[cps[0]] = id;
            }
        }
        const int spaceTok = vocab.count(0x20) ? vocab[0x20] : -1;

        // ---- lyrics
        std::vector<Line> lines;
        std::vector<Word> words;
        {
            std::ifstream f(OPEN_PATH(a.lyrics));
            if (!f) throw std::runtime_error("cannot open lyrics");
            std::string rec;
            while (std::getline(f, rec)) {
                if (!rec.empty() && rec.back() == '\r') rec.pop_back();
                if (rec.size() < 2) continue;
                if (rec[0] == 'L') {
                    Line l;
                    l.lrcStart = std::stod(rec.substr(2));
                    l.firstWord = static_cast<int>(words.size());
                    lines.push_back(l);
                } else if (rec[0] == 'W') {
                    if (lines.empty()) lines.push_back(Line{});
                    Word w;
                    w.line = static_cast<int>(lines.size()) - 1;
                    for (uint32_t cp : utf8Decode(rec.substr(2))) {
                        auto it = vocab.find(cp);
                        if (it != vocab.end() && cp != 0x20 && it->second != kBlank) w.tokens.push_back(it->second);
                    }
                    words.push_back(w);
                    lines.back().lastWord = static_cast<int>(words.size()) - 1;
                }
            }
        }
        if (words.empty()) throw std::runtime_error("no lyrics");

        // ---- audio
        std::vector<float> audio;
        {
            std::ifstream f(OPEN_PATH(a.audio), std::ios::binary | std::ios::ate);
            if (!f) throw std::runtime_error("cannot open audio");
            const auto size = static_cast<size_t>(f.tellg());
            f.seekg(0);
            audio.resize(size / sizeof(float));
            f.read(reinterpret_cast<char *>(audio.data()), static_cast<std::streamsize>(audio.size() * sizeof(float)));
        }
        if (audio.size() < kRate) throw std::runtime_error("audio too short");
        const double duration = static_cast<double>(audio.size()) / kRate;

        // ---- model
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "okj-align");
        auto makeOpts = [&](bool tryGpu, bool &gpuOut) {
            Ort::SessionOptions so;
            so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            if (a.threads > 0) so.SetIntraOpNumThreads(a.threads);
            gpuOut = false;
#ifdef OKJ_USE_DML
            if (tryGpu) {
                so.DisableMemPattern();
                so.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
                OrtStatus *st = OrtSessionOptionsAppendExecutionProvider_DML(so, 0);
                if (st == nullptr) gpuOut = true; else Ort::GetApi().ReleaseStatus(st);
            }
#else
            (void)tryGpu;
#endif
            return so;
        };
        bool gpu = false;
        std::unique_ptr<Ort::Session> session;
        {
            Ort::SessionOptions so = makeOpts(!a.cpuOnly, gpu);
            try {
#ifdef _WIN32
                session = std::make_unique<Ort::Session>(env, widen(a.model).c_str(), so);
#else
                session = std::make_unique<Ort::Session>(env, a.model.c_str(), so);
#endif
            } catch (const Ort::Exception &) {
                if (!gpu) throw;
                Ort::SessionOptions cpu = makeOpts(false, gpu);
#ifdef _WIN32
                session = std::make_unique<Ort::Session>(env, widen(a.model).c_str(), cpu);
#else
                session = std::make_unique<Ort::Session>(env, a.model.c_str(), cpu);
#endif
            }
        }
        std::cout << "DEVICE " << (gpu ? "gpu" : "cpu") << std::endl;

        std::vector<int> used;
        for (auto &w : words) used.insert(used.end(), w.tokens.begin(), w.tokens.end());
        if (spaceTok >= 0) used.push_back(spaceTok);
        Emissions em = computeEmissions(*session, audio, used);
        const int spaceCol = spaceTok >= 0 ? em.colOf[spaceTok] : -1;
        const int nW = static_cast<int>(words.size());

        // ---- 1. global alignment of the whole lyric text
        double gscore = forceAlign(em, 0, em.frames(), words, 0, nW - 1, spaceCol);
        std::cout << "SCORE " << gscore << std::endl;
        for (auto &w : words) w.conf = w.start >= 0 ? 1.0 : 0.0;

        // ---- 2. LRC line times: estimate offset, repair lines that landed far away
        std::vector<double> diffs;
        bool haveLrc = false;
        for (auto &l : lines) {
            if (l.lrcStart < 0 || l.lastWord < l.firstWord) continue;
            haveLrc = true;
            for (int w = l.firstWord; w <= l.lastWord; ++w)
                if (words[w].start >= 0) { diffs.push_back(words[w].start - l.lrcStart); break; }
        }
        if (haveLrc) {
            const double offset = median(diffs);
            std::cout << "OFFSET " << offset << std::endl;
            for (size_t li = 0; li < lines.size(); ++li) {
                Line &l = lines[li];
                if (l.lrcStart < 0 || l.lastWord < l.firstWord) continue;
                const double expect = l.lrcStart + offset;
                double got = -1;
                for (int w = l.firstWord; w <= l.lastWord; ++w)
                    if (words[w].start >= 0) { got = words[w].start; break; }
                if (got >= 0 && std::fabs(got - expect) < 2.5) continue;
                double nextStart = duration;
                for (size_t lj = li + 1; lj < lines.size(); ++lj)
                    if (lines[lj].lrcStart >= 0) { nextStart = lines[lj].lrcStart + offset; break; }
                const double ws = std::max(0.0, expect - 1.0);
                const double we = std::min(duration, std::max(nextStart + 0.5, expect + 2.0));
                const double score = forceAlign(em, frameAt(em, ws), frameAt(em, we), words, l.firstWord, l.lastWord, spaceCol);
                const bool ok = score > -3.0;
                for (int w = l.firstWord; w <= l.lastWord; ++w) {
                    if (!ok) words[w].start = words[w].end = -1;
                    words[w].conf = (ok && words[w].start >= 0) ? 0.6 : 0.0;
                }
                if (!ok) {
                    const int n = l.lastWord - l.firstWord + 1;
                    const double span = std::min(std::max(1.0, nextStart - expect - 0.3), 0.45 * n + 1.0);
                    for (int k = 0; k < n; ++k) {
                        words[l.firstWord + k].start = expect + span * k / n;
                        words[l.firstWord + k].end = expect + span * (k + 1) / n;
                    }
                }
            }
        }

        // ---- 3. fill words that could not be aligned (no usable letters, etc.)
        for (int i = 0; i < nW; ++i) {
            if (words[i].start >= 0) continue;
            int q = i + 1;
            while (q < nW && words[q].start < 0) ++q;
            const double a0 = i > 0 ? words[i - 1].end : 0.0;
            const double b0 = q < nW ? words[q].start : std::min(duration, a0 + 0.5 * (q - i));
            const int n = q - i;
            for (int k = 0; k < n; ++k) {
                words[i + k].start = a0 + (b0 - a0) * k / n;
                words[i + k].end = a0 + (b0 - a0) * (k + 1) / n;
                words[i + k].conf = 0;
            }
            i = q - 1;
        }
        for (int i = 1; i < nW; ++i) {
            if (words[i].start < words[i - 1].start) words[i].start = words[i - 1].start;
            if (words[i].end < words[i].start + 0.05) words[i].end = words[i].start + 0.05;
        }

        std::ofstream o(OPEN_PATH(a.out));
        if (!o) throw std::runtime_error("cannot write output");
        o.setf(std::ios::fixed);
        o.precision(3);
        for (auto &w : words) o << "W\t" << w.start << "\t" << w.end << "\t" << w.conf << "\n";
        std::cout << "DONE" << std::endl;
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "ERROR " << e.what() << std::endl;
        std::cout << "ERROR " << e.what() << std::endl;
        return 1;
    }
}
