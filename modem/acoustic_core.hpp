// Acoustic PHY v4 — single implementation shared by the PC bridge (DLL) and the phone app (JNI).
//
// Frame:  [dual-subband chirp][gap][OFDM sym]x2 (6B) or x3 (16B).  No training symbol: the channel is
//         estimated from the chirp + pilots with an LMMSE smoother, then refined with the decoder's own
//         soft decisions (turbo iterations).
// Copies: a frame may be sent several times back to back at a fixed spacing. Each copy maps coded bits to
//         different tones. The receiver decodes after the first copy when it can, otherwise it sums the soft
//         information of all copies before decoding.
// RX is streaming: each 10 ms hop costs a few FFTs, and a frame is decoded once, as soon as it has ended.
#pragma once
#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace ac {

using cf = std::complex<float>;
constexpr float kPi = 3.14159265358979323846f;
constexpr int FS = 48000;
constexpr int N = 2048;          // OFDM FFT
constexpr int CP = 480;          // 10 ms
constexpr int LC = 1248;         // chirp, 26 ms
constexpr int GAP = 384;         // 8 ms after the chirp
constexpr int MARGIN = 96;       // FFT window starts 2 ms early: tolerates a path arriving before the peak
constexpr int SYM = N + CP;
constexpr int COPY_GAP = 96;     // 2 ms between copies
constexpr int FIR_D = 192;       // half length of the band filters (4 ms)
constexpr int HOP = 480;         // 10 ms
constexpr int BLK = 4096;        // front-end FFT
constexpr int PILOT_STRIDE = 9;
constexpr float CHIRP_AMP = 1.25f;
constexpr float TX_RMS = 0.30f;  // OFDM rms at scale 1.0 (same as PHY v3)

inline int nsyms(int plen) { return plen == 6 ? 2 : 3; }
inline int frame_len(int plen) { return LC + GAP + nsyms(plen) * SYM; }
inline int copy_spacing(int plen) { return frame_len(plen) + COPY_GAP; }

// ---------------------------------------------------------------- FFT (Stockham radix-2, planned twiddles)
class Fft {
public:
    explicit Fft(int n) : n_(n), tw_(n / 2), tmp_(n) {
        for (int i = 0; i < n / 2; ++i) tw_[i] = std::polar(1.0f, -2.0f * kPi * i / n);
    }
    void fwd(cf* a) const { run(a, false); }
    void inv(cf* a) const { run(a, true); }  // unscaled
private:
    void run(cf* a, bool inv) const {
        cf *x = a, *y = tmp_.data();
        for (int half = n_ / 2, s = 1; half >= 1; half >>= 1, s <<= 1) {
            for (int p = 0; p < half; ++p) {
                const cf w0 = tw_[p * s];
                const float wr = w0.real(), wi = inv ? -w0.imag() : w0.imag();
                const float* xa = reinterpret_cast<const float*>(x + s * p);
                const float* xb = reinterpret_cast<const float*>(x + s * (p + half));
                float* y0 = reinterpret_cast<float*>(y + s * 2 * p);
                float* y1 = reinterpret_cast<float*>(y + s * (2 * p + 1));
                for (int q = 0; q < 2 * s; q += 2) {
                    const float ar = xa[q], ai = xa[q + 1], br = xb[q], bi = xb[q + 1];
                    y0[q] = ar + br; y0[q + 1] = ai + bi;
                    const float dr = ar - br, di = ai - bi;
                    y1[q] = dr * wr - di * wi; y1[q + 1] = dr * wi + di * wr;
                }
            }
            std::swap(x, y);
        }
        if (x != a) std::memcpy(a, x, sizeof(cf) * n_);
    }
    int n_;
    std::vector<cf> tw_;
    mutable std::vector<cf> tmp_;
};

struct Rng {  // splitmix64
    uint64_t s;
    uint64_t next() {
        uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    int below(int n) { return static_cast<int>(next() % static_cast<uint64_t>(n)); }
};

// ---------------------------------------------------------------- K=7 (133,171) code
struct Code {
    static constexpr int M = 6, S = 64;
    uint8_t out[S][2];  // bit0 = G0, bit1 = G1
    Code() {
        for (int s = 0; s < S; ++s)
            for (int b = 0; b < 2; ++b) {
                int r = (s << 1) | b;
                out[s][b] = static_cast<uint8_t>(par(r & 0133) | (par(r & 0171) << 1));
            }
    }
    static int par(int x) { int c = 0; while (x) { c ^= x & 1; x >>= 1; } return c; }

    std::vector<uint8_t> encode(const std::vector<uint8_t>& info) const {
        std::vector<uint8_t> o;
        int s = 0;
        for (size_t i = 0; i < info.size() + M; ++i) {
            int b = i < info.size() ? info[i] : 0;
            o.push_back(out[s][b] & 1); o.push_back(out[s][b] >> 1);
            s = ((s << 1) | b) & 63;
        }
        return o;
    }
    // Max-log BCJR. L: channel LLR per coded bit (+ => 1). Returns info bits; post = a-posteriori LLR per coded bit.
    void decode(const std::vector<float>& L, int n_info, std::vector<uint8_t>& info, std::vector<float>& post) const {
        const int T = n_info + M;
        alpha.assign((T + 1) * S, -1e9f); beta.assign((T + 1) * S, -1e9f);
        alpha[0] = 0.f; beta[T * S] = 0.f;
        info.assign(n_info, 0); post.assign(2 * T, 0.f);
        for (int t = 0; t < T; ++t) {
            const float g[4] = {-0.5f * (L[2*t] + L[2*t+1]), 0.5f * (L[2*t] - L[2*t+1]),
                                0.5f * (-L[2*t] + L[2*t+1]), 0.5f * (L[2*t] + L[2*t+1])};
            const float* a = &alpha[t * S]; float* n = &alpha[(t + 1) * S];
            const int bmax = t < n_info ? 2 : 1;
            for (int ns = 0; ns < S; ++ns) {
                const int b = ns & 1;
                if (b >= bmax) continue;
                const int p0 = ns >> 1, p1 = p0 | 32;
                n[ns] = std::max(a[p0] + g[out[p0][b]], a[p1] + g[out[p1][b]]);
            }
        }
        for (int t = T - 1; t >= 0; --t) {
            const float g[4] = {-0.5f * (L[2*t] + L[2*t+1]), 0.5f * (L[2*t] - L[2*t+1]),
                                0.5f * (-L[2*t] + L[2*t+1]), 0.5f * (L[2*t] + L[2*t+1])};
            const float* bn = &beta[(t + 1) * S]; float* bt = &beta[t * S]; const float* a = &alpha[t * S];
            const int bmax = t < n_info ? 2 : 1;
            float m[4] = {-1e9f, -1e9f, -1e9f, -1e9f}, mb[2] = {-1e9f, -1e9f};
            for (int s = 0; s < S; ++s) {
                float best = -1e9f;
                for (int b = 0; b < bmax; ++b) {
                    const int o = out[s][b];
                    const float v = g[o] + bn[((s << 1) | b) & 63];
                    best = std::max(best, v);
                    const float w = a[s] + v;
                    m[o] = std::max(m[o], w);
                    mb[b] = std::max(mb[b], w);
                }
                bt[s] = best;
            }
            post[2*t] = std::max(m[1], m[3]) - std::max(m[0], m[2]);
            post[2*t+1] = std::max(m[2], m[3]) - std::max(m[0], m[1]);
            if (t < n_info) info[t] = mb[1] > mb[0];
        }
    }
private:
    mutable std::vector<float> alpha, beta;
};

inline uint16_t crc16(const uint8_t* d, int n, uint16_t init) {
    uint16_t c = init;
    for (int i = 0; i < n; ++i) {
        c ^= static_cast<uint16_t>(d[i] << 8);
        for (int b = 0; b < 8; ++b) c = (c & 0x8000) ? static_cast<uint16_t>((c << 1) ^ 0x1021) : static_cast<uint16_t>(c << 1);
    }
    return c;
}

// ---------------------------------------------------------------- tables for one direction (band 0 = A, 1 = B)
struct Phy {
    int band;
    struct Sub { int k0, K; std::vector<int> pilot, data; };  // indices relative to k0
    Sub sub[2];
    int ndata = 0;                                   // data tones per symbol, both subbands
    std::vector<float> pilot_re[3][2], pilot_im[3][2];
    std::vector<cf> chirp[2];                        // analytic, unit rms (real part)
    std::vector<float> chirp_sum;                    // transmitted chirp
    float chirp_e[2];
    std::vector<cf> chirp_spec[2];                   // spectrum on the active tones, as transmitted
    int rank[2];                                     // channel prior: h = F w, w ~ CN(0, g I)
    static constexpr int KP = 80, RP = 24;           // room for the tones of a subband / the largest rank
    float Fr[2][RP][KP] = {}, Fi[2][RP][KP] = {};    // F by column
    std::vector<float> fir[2];                       // |zero-phase response| on BLK bins
    std::vector<int> map[2][2];                      // [plen==16][copy&1]: slot -> coded bit
    std::vector<uint8_t> scr[2][2];
    std::vector<std::array<int16_t, 3>> slot;        // slot within a symbol -> (subband, rel bin)
    Code code;
    Fft fft{N}, fblk{BLK};

    static float edge(int b, int s, int i) {
        static const float e[2][2][2] = {{{8200, 9900}, {12500, 14200}}, {{10400, 12000}, {14700, 16400}}};
        return e[b][s][i];
    }
    uint16_t crc_init(int plen) const { return static_cast<uint16_t>(0xFFFF ^ (band ? 0x3C5A : 0) ^ (plen << 3)); }
    int coded_len(int plen) const { return ((plen + 2) * 8 + Code::M) * 2; }

    explicit Phy(int b) : band(b) {
        const float df = static_cast<float>(FS) / N;
        Rng rng{0xAC0571Cull + b};
        for (int s = 0; s < 2; ++s) {
            Sub& u = sub[s];
            u.k0 = static_cast<int>(std::ceil(edge(b, s, 0) / df));
            u.K = static_cast<int>(std::floor(edge(b, s, 1) / df)) - u.k0 + 1;
            for (int i = 0; i < u.K; ++i) {
                const bool p = (i % PILOT_STRIDE == PILOT_STRIDE / 2) || i == 0 || i == u.K - 1;
                (p ? u.pilot : u.data).push_back(i);
            }
            for (int i : u.data) slot.push_back({static_cast<int16_t>(s), static_cast<int16_t>(i), 0});
            for (int q = 0; q < 3; ++q)
                for (size_t i = 0; i < u.pilot.size(); ++i) {
                    const float a = kPi / 4 + kPi / 2 * rng.below(4);
                    pilot_re[q][s].push_back(std::cos(a)); pilot_im[q][s].push_back(std::sin(a));
                }
        }
        ndata = static_cast<int>(slot.size());
        build_chirp();
        build_rcorr();
        build_fir();
        for (int l = 0; l < 2; ++l) for (int c = 0; c < 2; ++c) build_map(l, c);
    }

    int cap(int plen) const { return ndata * nsyms(plen); }

    // ---- TX
    std::vector<float> encode(const uint8_t* p, int plen, int copy) const {
        const int l = plen == 16, c = copy & 1, ns = nsyms(plen);
        std::vector<uint8_t> raw(p, p + plen), info;
        const uint16_t crc = crc16(p, plen, crc_init(plen));
        raw.push_back(static_cast<uint8_t>(crc >> 8)); raw.push_back(static_cast<uint8_t>(crc));
        for (uint8_t v : raw) for (int i = 7; i >= 0; --i) info.push_back((v >> i) & 1);
        const auto cb = code.encode(info);
        std::vector<float> w(frame_len(plen), 0.f);
        for (int i = 0; i < LC; ++i) w[i] = CHIRP_AMP * chirp_sum[i];
        const int nact = sub[0].K + sub[1].K;
        const float sc = 1.0f / std::sqrt(nact * 0.5f);  // unit rms after Re()
        std::vector<cf> X(N);
        for (int q = 0; q < ns; ++q) {
            std::fill(X.begin(), X.end(), cf(0, 0));
            for (int s = 0; s < 2; ++s)
                for (size_t i = 0; i < sub[s].pilot.size(); ++i)
                    X[sub[s].k0 + sub[s].pilot[i]] = cf(pilot_re[q][s][i], pilot_im[q][s][i]);
            for (int i = 0; i < ndata; ++i) {
                const int j = q * ndata + i;
                const int bit = cb[map[l][c][j]] ^ scr[l][c][j];
                X[sub[slot[i][0]].k0 + slot[i][1]] = cf(bit ? 1.f : -1.f, 0.f);
            }
            fft.inv(X.data());
            float* o = &w[LC + GAP + q * SYM];
            for (int i = 0; i < SYM; ++i) o[i] = clip(X[(i + N - CP) % N].real() * sc);
        }
        w = txfilter(w);
        for (float& v : w) v *= TX_RMS;
        return w;
    }

private:
    static float clip(float x) {
        const float k = 2.4f, h = 0.8f, a = std::fabs(x);
        return a <= k ? x : std::copysign(k + h * std::tanh((a - k) / h), x);
    }
    void build_chirp() {
        chirp_sum.assign(LC, 0.f);
        for (int s = 0; s < 2; ++s) {
            const double T = static_cast<double>(LC) / FS;
            double f0 = edge(band, s, 0), f1 = edge(band, s, 1);
            if (s) std::swap(f0, f1);
            chirp[s].resize(LC);
            double e = 0;
            for (int i = 0; i < LC; ++i) {
                const double t = static_cast<double>(i) / FS, x = static_cast<double>(i) / (LC - 1), a = 0.15;
                double wv = 1.0;
                if (x < a / 2) wv = 0.5 * (1 + std::cos(M_PI * (2 * x / a - 1)));
                else if (x > 1 - a / 2) wv = 0.5 * (1 + std::cos(M_PI * (2 * x / a - 2 / a + 1)));
                const double ph = 2 * M_PI * (f0 * t + 0.5 * (f1 - f0) / T * t * t);
                chirp[s][i] = cf(static_cast<float>(wv * std::cos(ph)), static_cast<float>(wv * std::sin(ph)));
                e += 0.5 * wv * wv;
            }
            const float g = static_cast<float>(1.0 / std::sqrt(e / LC));
            for (auto& v : chirp[s]) v *= g;
            for (int i = 0; i < LC; ++i) chirp_sum[i] += chirp[s][i].real() * static_cast<float>(M_SQRT1_2);
            chirp_e[s] = 0;
            for (auto& v : chirp[s]) chirp_e[s] += std::norm(v);
        }
        // Spectrum of what is actually sent, on the analytic scale used by the receiver (2*Re -> analytic)
        std::vector<cf> b(N, cf(0, 0));
        for (int i = 0; i < LC; ++i) b[i] = cf(2.f * CHIRP_AMP * chirp_sum[i], 0);
        fft.fwd(b.data());
        // Receiver tone scale: a data tone of +-1 appears as N * sc on the analytic signal
        const float sc = N / std::sqrt((sub[0].K + sub[1].K) * 0.5f);
        for (int s = 0; s < 2; ++s)
            for (int i = 0; i < sub[s].K; ++i) chirp_spec[s].push_back(b[sub[s].k0 + i] / sc);
    }
    void build_rcorr() {  // prior power-delay profile: strong direct cluster + 4 ms reverberant tail, then pivoted Cholesky
        for (int s = 0; s < 2; ++s) {
            const int K = sub[s].K;
            std::vector<std::complex<double>> r(K);
            for (int d = 0; d < K; ++d) {
                std::complex<double> acc = 0; double tot = 0;
                for (int n = -24; n < 480; n += 2) {
                    const double p = (n < 36 ? 0.7 / 30 : 0.0) + 0.3 / 96 * std::exp(-(n + 24) / 192.0);
                    acc += p * std::polar(1.0, -2 * M_PI * d * n / N); tot += p;
                }
                r[d] = acc / tot;
            }
            auto R = [&](int i, int j) { return i >= j ? r[i - j] : std::conj(r[j - i]); };
            std::vector<std::vector<std::complex<double>>> col;
            std::vector<double> d(K, 1.0);
            while (static_cast<int>(col.size()) < 24) {
                const int pv = static_cast<int>(std::max_element(d.begin(), d.end()) - d.begin());
                if (d[pv] < 4e-3) break;
                std::vector<std::complex<double>> c(K);
                for (int i = 0; i < K; ++i) {
                    c[i] = R(i, pv);
                    for (auto& q : col) c[i] -= q[i] * std::conj(q[pv]);
                    c[i] /= std::sqrt(d[pv]);
                }
                for (int i = 0; i < K; ++i) d[i] = std::max(0.0, d[i] - std::norm(c[i]));
                col.push_back(c);
            }
            rank[s] = static_cast<int>(col.size());
            for (int i = 0; i < K; ++i) for (int j = 0; j < rank[s]; ++j) { Fr[s][j][i] = static_cast<float>(col[j][i].real()); Fi[s][j][i] = static_cast<float>(col[j][i].imag()); }
        }
    }
    void build_fir() {  // windowed-sinc band filters, zero phase, half length FIR_D
        for (int s = 0; s < 2; ++s) {
            const double fl = (edge(band, s, 0) - 170) / FS, fh = (edge(band, s, 1) + 170) / FS;
            std::vector<cf> h(BLK, cf(0, 0));
            for (int n = -FIR_D; n <= FIR_D; ++n) {
                const double v = n ? (std::sin(2 * M_PI * fh * n) - std::sin(2 * M_PI * fl * n)) / (M_PI * n) : 2 * (fh - fl);
                const double x = 0.5 + 0.5 * n / (FIR_D + 1);
                const double w = 0.42 - 0.5 * std::cos(2 * M_PI * x) + 0.08 * std::cos(4 * M_PI * x);
                h[(n + BLK) % BLK] = cf(static_cast<float>(v * w), 0);
            }
            fblk.fwd(h.data());
            fir[s].resize(BLK);
            for (int i = 0; i < BLK; ++i) fir[s][i] = i < BLK / 2 ? h[i].real() : 0.f;
        }
    }
    std::vector<float> txfilter(const std::vector<float>& w) const {  // removes clipping/edge splatter outside our band
        const int L = 16384;
        static thread_local std::unique_ptr<Fft> f;
        if (!f) f.reset(new Fft(L));
        std::vector<cf> a(L, cf(0, 0)), h(BLK), H(L, cf(0, 0));
        for (size_t i = 0; i < w.size(); ++i) a[i] = cf(w[i], 0);
        for (int i = 0; i < BLK; ++i) h[i] = cf(fir[0][i] + fir[1][i], 0);
        fblk.inv(h.data());
        for (int n = -FIR_D; n <= FIR_D; ++n) H[(n + L) % L] = h[(n + BLK) % BLK] / static_cast<float>(BLK);
        f->fwd(a.data()); f->fwd(H.data());
        for (int i = 0; i < L; ++i) a[i] *= H[i];
        f->inv(a.data());
        std::vector<float> o(w.size());
        for (size_t i = 0; i < w.size(); ++i) o[i] = 2.f * a[i].real() / L;
        const int ramp = 48;
        for (int i = 0; i < ramp; ++i) {
            const float r = 0.5f - 0.5f * std::cos(kPi * (i + 0.5f) / ramp);
            o[i] *= r; o[o.size() - 1 - i] *= r;
        }
        return o;
    }
    // Consecutive coded bits cycle through (symbol, subband) cells; repeated bits land in the opposite cell, and the
    // second copy swaps subbands, so losing one symbol or one subband never erases a run of the code.
    void build_map(int l, int c) {
        const int plen = l ? 16 : 6, ns = nsyms(plen), cl = coded_len(plen), total = cap(plen);
        std::vector<std::vector<int>> cell(ns * 2);
        for (int q = 0; q < ns; ++q)
            for (int i = 0; i < ndata; ++i) cell[q * 2 + slot[i][0]].push_back(q * ndata + i);
        Rng rng{0x51ABull + 97 * l + 31 * c + 7 * band};
        for (auto& v : cell) for (int i = static_cast<int>(v.size()) - 1; i > 0; --i) std::swap(v[i], v[rng.below(i + 1)]);
        std::vector<size_t> used(cell.size(), 0);
        map[l][c].assign(total, 0); scr[l][c].assign(total, 0);
        for (int i = 0; i < total; ++i) {
            const int bit = i % cl, rep = i / cl;
            int want = ((bit % ns + rep) % ns) * 2 + ((bit / ns + bit + rep + c) & 1);
            while (used[want] >= cell[want].size()) want = (want + 1) % static_cast<int>(cell.size());
            map[l][c][cell[want][used[want]++]] = bit;
        }
        for (auto& v : scr[l][c]) v = rng.next() & 1;
    }
};

struct Frame {
    int plen = 0;
    uint8_t payload[16] = {0};
    float snr_db = 0;      // in-band signal to noise seen by the decoder
    float snr_sub[2] = {0, 0};  // the same for the lower and the upper subband alone
    float quality = 0;     // agreement between soft input and the decoded codeword (1 = perfect)
    int copies = 1;        // copies combined
    int iters = 0;
    int copy_index = 0;    // which copy completed the frame
    int64_t start = 0;     // sample index of the first copy's chirp that was used
    int64_t emitted = 0;   // input sample count when the frame was delivered
};

// ---------------------------------------------------------------- streaming receiver
class Receiver {
public:
    float det_thresh = 0.70f;
    float pair_thresh = 0.50f;        // weaker evidence is enough where a sibling copy is expected
    int max_iters = 3;
    bool combine = true;
    // counters
    int64_t n_cands = 0, n_attempts = 0;
    double max_hop_us = 0;

    explicit Receiver(int band) : phy_(band) {
        raw_.assign(BLK, 0.f);
        for (int s = 0; s < 2; ++s) {
            y_[s].assign(RING, cf(0, 0));
            cspec_[s].assign(BLK, cf(0, 0));
            for (int i = 0; i < LC; ++i) cspec_[s][i] = phy_.chirp[s][i];
            phy_.fblk.fwd(cspec_[s].data());
            for (auto& v : cspec_[s]) v = std::conj(v);
            bg_[s].assign(phy_.sub[s].K, 1e-9f);
            psm_[s].assign(phy_.sub[s].K, 0.f);
        }
        tap_.assign(RING, 0.f); rake_.assign(RING, 0.f);
    }

    std::vector<Frame> push(const float* x, int n) {
        std::vector<Frame> out;
        while (n > 0) {
            const int m = std::min(n, HOP - fill_);
            std::memcpy(hop_ + fill_, x, m * sizeof(float));
            fill_ += m; x += m; n -= m;
            if (fill_ == HOP) {
                fill_ = 0;
                const auto t0 = std::chrono::steady_clock::now();
                hop(out);
                max_hop_us = std::max(max_hop_us, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
            }
        }
        return out;
    }
    const Phy& phy() const { return phy_; }

private:
    static constexpr int RING = 1 << 16;  // 1.37 s of band-filtered history
    static constexpr int NMS = 600;
    static constexpr int RAKE = 144;      // chirp energy arriving within 3 ms counts as one arrival
    struct Cand { int64_t s; float nc; bool done6 = false, done16 = false, virt = false; };
    struct Obs {                      // demodulated tones of one received copy
        int64_t s = -1; int plen = 0;
        std::vector<cf> yc[2];        // chirp window
        std::vector<cf> y[3][2];      // symbols
        // state refined by the iterations
        std::vector<cf> h[2]; std::vector<float> herr[2];
        float sig2[3][2]; float ppm = 0;
        std::vector<cf> rot[3][2];    // undoes the clock offset `ppm` on every tone
        std::vector<float> xbar;      // soft data symbols (slot order), empty on the first pass
        bool prepared = false;
        int c = 0;                    // copy mapping
    };
    Phy phy_;
    std::vector<float> raw_;
    float hop_[HOP];
    int fill_ = 0;
    int64_t t_end_ = 0;               // raw samples consumed
    int64_t y_end_ = 0;               // filtered samples available: [.., y_end_)
    std::vector<cf> y_[2], cspec_[2];
    std::vector<float> tap_, rake_, bg_[2], psm_[2];
    int64_t tap_end_ = 0, rk_end_ = 0, scan_ = 0;

    std::deque<std::vector<float>> bgh_[2];
    int hopn_ = 0;
    std::vector<Cand> cands_;
    std::vector<std::pair<int64_t, int64_t>> done_;  // occupied spans of decoded frames
    float ppm_track_ = 0; int ppm_n_ = 0;
    std::vector<cf> X_{std::vector<cf>(BLK)}, A_{std::vector<cf>(BLK)};

    cf yat(int s, int64_t i) const { return y_[s][static_cast<size_t>(i) & (RING - 1)]; }
    float tapat(int64_t i) const { return (i < 0 || i >= tap_end_ || i < tap_end_ - RING + 1) ? 0.f : tap_[static_cast<size_t>(i) & (RING - 1)]; }
    float rkat(int64_t i) const { return (i < 0 || i >= rk_end_ || i < rk_end_ - RING + RAKE) ? 0.f : rake_[static_cast<size_t>(i) & (RING - 1)]; }

    void hop(std::vector<Frame>& out) {
        std::memmove(raw_.data(), raw_.data() + HOP, (BLK - HOP) * sizeof(float));
        std::memcpy(raw_.data() + BLK - HOP, hop_, sizeof(hop_));
        t_end_ += HOP;
        for (int i = 0; i < BLK; ++i) X_[i] = cf(raw_[i], 0);
        phy_.fblk.fwd(X_.data());
        const int64_t base = t_end_ - BLK;
        const int w1 = BLK - FIR_D - LC + 1, w0 = w1 - HOP;   // new chirp start positions
        float stat[2][HOP];
        for (int s = 0; s < 2; ++s) {
            for (int i = 0; i < BLK; ++i) A_[i] = X_[i] * (2.f * phy_.fir[s][i] / BLK);  // analytic, unit gain
            std::vector<cf> B(BLK);
            for (int i = 0; i < BLK; ++i) B[i] = A_[i] * cspec_[s][i];
            phy_.fblk.inv(A_.data()); phy_.fblk.inv(B.data());
            for (int w = BLK - FIR_D - HOP; w < BLK - FIR_D; ++w) y_[s][static_cast<size_t>(base + w) & (RING - 1)] = A_[w];
            double e = 1e-12;
            for (int i = 0; i < LC; ++i) e += std::norm(A_[w0 + i]);
            for (int i = 0; i < HOP; ++i) {
                stat[s][i] = std::norm(B[w0 + i]) / (static_cast<float>(e) * phy_.chirp_e[s]);
                e += std::norm(A_[w0 + i + LC]) - std::norm(A_[w0 + i]);
                if (e < 1e-12) e = 1e-12;
            }
        }
        for (int i = 0; i < HOP; ++i) tap_[static_cast<size_t>(base + w0 + i) & (RING - 1)] = base + w0 + i < 0 ? 0.f : 0.5f * (stat[0][i] + stat[1][i]);
        tap_end_ = base + w1; y_end_ = t_end_ - FIR_D;
        rk_end_ = std::max<int64_t>(rk_end_, tap_end_ - RAKE - HOP);
        for (double sum = -1; rk_end_ < tap_end_ - RAKE; ++rk_end_) {
            if (sum < 0) { sum = 0; for (int i = 0; i < RAKE; ++i) sum += tapat(rk_end_ + i); }
            rake_[static_cast<size_t>(rk_end_) & (RING - 1)] = std::sqrt(std::max(0.f, static_cast<float>(sum)) / 14.f);
            sum = std::max(0.0, sum + tapat(rk_end_ + RAKE) - tapat(rk_end_));
        }
        if (++hopn_ % 4 == 0) background();
        detect();
        decode_ready(out);
    }

    // Minimum-statistics noise floor per tone (finds steady tones / hiss even while frames come and go)
    void background() {
        if (y_end_ < N) return;
        std::vector<cf> b(N);
        for (int s = 0; s < 2; ++s) {
            for (int i = 0; i < N; ++i) b[i] = yat(s, y_end_ - N + i);
            phy_.fft.fwd(b.data());
            const int K = phy_.sub[s].K, k0 = phy_.sub[s].k0;
            for (int i = 0; i < K; ++i) {
                float a = 0; int c = 0;
                for (int d = -2; d <= 2; ++d) if (i + d >= 0 && i + d < K) { a += std::norm(b[k0 + i + d]); ++c; }
                psm_[s][i] = psm_[s][i] > 0 ? 0.6f * psm_[s][i] + 0.4f * a / c : a / c;
            }
            bgh_[s].push_back(psm_[s]);
            if (bgh_[s].size() > 36) bgh_[s].pop_front();
            for (int i = 0; i < K; ++i) {
                float m = 1e30f;
                for (auto& v : bgh_[s]) m = std::min(m, v[i]);
                bg_[s][i] = 1.6f * m + 1e-9f;
            }
        }
    }

    void detect() {
        for (; scan_ < rk_end_ - NMS; ++scan_) {
            const float v = rkat(scan_);
            if (v < det_thresh || scan_ < NMS) continue;
            bool peak = true;
            for (int d = 1; d <= NMS && peak; ++d) peak = rkat(scan_ - d) < v && rkat(scan_ + d) <= v;
            if (!peak) continue;
            int64_t best = scan_;  // frame timing follows the strongest single arrival
            for (int64_t i = scan_ - 24; i < scan_ + RAKE + 24; ++i) if (tapat(i) > tapat(best)) best = i;
            cands_.push_back({best, v}); ++n_cands;
        }
    }

    int64_t ready_at(int64_t s, int plen) const { return s + frame_len(plen) - MARGIN; }

    // Already explained by a decoded frame? A clear new chirp inside its span is not: an urgent card may have cut the frame
    // short, and the remainder was enough to decode it.
    bool occupied(const Cand& c) const {
        for (auto& d : done_) if (c.s > d.first - LC / 2 && c.s < (c.virt ? d.second : d.first + LC) - LC / 2) return true;
        return false;
    }

    void decode_ready(std::vector<Frame>& out) {
        for (size_t i = 0; i < cands_.size(); ++i) {
            for (int plen : {6, 16}) {
                Cand c = cands_[i];
                if ((plen == 6 ? c.done6 : c.done16) || y_end_ < ready_at(c.s, plen)) continue;
                (plen == 6 ? cands_[i].done6 : cands_[i].done16) = true;
                if (occupied(c)) continue;
                Frame f;
                if (attempt(c, plen, f)) {
                    f.emitted = t_end_;
                    done_.push_back({c.s, c.s + frame_len(plen)});
                    out.push_back(f);
                } else if (combine && !c.virt) {
                    // The next copy may be too weak to be detected on its own: look where it must be.
                    cands_.push_back({c.s + copy_spacing(plen), 0.f, plen == 16, plen == 6, true});
                }
            }
        }
        cands_.erase(std::remove_if(cands_.begin(), cands_.end(), [&](const Cand& c) { return c.done6 && c.done16; }), cands_.end());
        while (!done_.empty() && done_.front().second < t_end_ - RING) done_.erase(done_.begin());
    }

    float near(int64_t s) const { float m = 0; for (int d = -RAKE; d <= 24; d += 8) m = std::max(m, rkat(s + d)); return m; }

    bool attempt(const Cand& c, int plen, Frame& f) {
        const int64_t sp = copy_spacing(plen);
        Obs o0; bool have0 = false;
        auto obs = [&](int64_t s, int copy) { Obs o; observe(s, plen, o); o.c = copy; return o; };
        if (!c.virt) {
            o0 = obs(c.s, 0); have0 = true;
            for (int m = 0; m < 2; ++m) { std::vector<Obs> v{o0}; v[0].c = m; if (joint(v, plen, f)) { f.copy_index = m; return true; } }
        }
        if (!combine || c.s - sp < y_end_ - RING + N || c.s - sp < N) return false;
        // Combine with the previous copy / previous two copies when there is any sign of a chirp there
        const float p1 = near(c.s - sp);
        if (p1 < pair_thresh) return false;
        if (!have0) o0 = obs(c.s, 0);
        Obs o1 = obs(c.s - sp, 0);
        for (int m = 0; m < 2; ++m) {
            std::vector<Obs> v{o1, o0}; v[0].c = m; v[1].c = 1 - m;
            if (joint(v, plen, f)) { f.copy_index = same(v[0], f) ? 1 + m : v[1].c; return true; }
        }
        if (c.s - 2 * sp > y_end_ - RING + N && c.s - 2 * sp > N && near(c.s - 2 * sp) >= pair_thresh) {
            std::vector<Obs> v{obs(c.s - 2 * sp, 0), o1, o0}; v[0].c = 0; v[1].c = 1; v[2].c = 0;
            if (joint(v, plen, f)) { f.copy_index = same(v[1], f) ? (same(v[0], f) ? 2 : 1) : 0; return true; }
        }
        return false;
    }

    // Did this observation really carry the decoded frame, or was it some other frame that did no harm?
    bool same(const Obs& o, const Frame& f) const {
        std::vector<float> L(phy_.coded_len(f.plen), 0.f);
        llrs(o, L);
        uint8_t raw[18]; std::memcpy(raw, f.payload, f.plen);
        const int crc = crc16(raw, f.plen, phy_.crc_init(f.plen));
        raw[f.plen] = static_cast<uint8_t>(crc >> 8); raw[f.plen + 1] = static_cast<uint8_t>(crc);
        std::vector<uint8_t> info((f.plen + 2) * 8);
        for (size_t i = 0; i < info.size(); ++i) info[i] = (raw[i / 8] >> (7 - i % 8)) & 1;
        const auto cb = phy_.code.encode(info);
        float a = 0, b = 1e-9f;
        for (size_t i = 0; i < L.size(); ++i) { a += cb[i] ? L[i] : -L[i]; b += std::fabs(L[i]); }
        return a > 0.25f * b;
    }

    // Cut, impulse-limit and FFT one received copy
    void observe(int64_t s, int plen, Obs& o) {
        o.s = s; o.plen = plen;
        const int ns = nsyms(plen), len = frame_len(plen);
        std::vector<float> mag(len / 4);
        std::vector<cf> b(N);
        for (int q = 0; q < 2; ++q) {
            for (int i = 0; i < len / 4; ++i) mag[i] = std::norm(yat(q, s + 4 * i));
            std::nth_element(mag.begin(), mag.begin() + mag.size() / 2, mag.end());
            const float lim = 2.8f * std::sqrt(mag[mag.size() / 2]) + 1e-9f, lim2 = lim * lim;
            auto get = [&](int64_t i) { cf v = yat(q, i); const float n = std::norm(v); return n > lim2 ? v * (lim / std::sqrt(n)) : v; };
            const int K = phy_.sub[q].K, k0 = phy_.sub[q].k0;
            auto tones = [&](int64_t from, int cnt, std::vector<cf>& dst) {
                for (int i = 0; i < N; ++i) b[i] = i < cnt ? get(from + i) : cf(0, 0);
                phy_.fft.fwd(b.data());
                dst.resize(K);
                for (int i = 0; i < K; ++i)  // refer the phase to the true start of the block
                    dst[i] = b[k0 + i] * std::polar(1.f, 2 * kPi * static_cast<float>((static_cast<int64_t>(k0 + i) * MARGIN) % N) / N);
            };
            tones(s - MARGIN, MARGIN + LC + GAP - MARGIN, o.yc[q]);
            for (int i = 0; i < ns; ++i) tones(s + LC + GAP + i * SYM + CP - MARGIN, N, o.y[i][q]);
        }
        for (auto& r : o.sig2) r[0] = r[1] = -1;
        set_ppm(o, ppm_track_);
        // First pass (chirp + pilots only) does not depend on which copy this is, so do it once
        for (int q = 0; q < 2; ++q) estimate(o, q);
        noise(o); track(o, false);
        for (int q = 0; q < 2; ++q) estimate(o, q);
        noise(o);
    }

    void set_ppm(Obs& o, float ppm) const {
        o.ppm = ppm;
        for (int sy = 0; sy < nsyms(o.plen); ++sy)
            for (int q = 0; q < 2; ++q) {
                const float a = 2 * kPi / N * ppm * 1e-6f * t_sym(sy);
                const cf step = std::polar(1.f, a);
                cf v = std::polar(1.f, a * phy_.sub[q].k0);
                o.rot[sy][q].resize(phy_.sub[q].K);
                for (auto& r : o.rot[sy][q]) { r = v; v *= step; }
            }
    }

    static float t_sym(int i) { return LC / 2.f + GAP + CP + N / 2.f + i * SYM; }  // centre, relative to chirp centre

    // LMMSE channel estimate for one subband from chirp, pilots and (if available) soft data
    void estimate(Obs& o, int q) {
        const auto& u = phy_.sub[q];
        const int K = u.K, ns = nsyms(o.plen);
        std::vector<cf> num(K); std::vector<float> den(K);
        float bgm = 0; for (float v : bg_[q]) bgm += v; bgm /= K;
        auto shape = [&](int i) { return std::min(30.f, std::max(0.3f, bg_[q][i] / bgm)); };
        auto s2 = [&](int sy) { return o.sig2[sy][q] > 0 ? o.sig2[sy][q] : bgm; };
        const float wc = static_cast<float>(N) / (LC + GAP);
        for (int i = 0; i < K; ++i) {
            const float w = wc / (s2(0) * shape(i));
            num[i] = std::conj(phy_.chirp_spec[q][i]) * o.yc[q][i] * w;
            den[i] = std::norm(phy_.chirp_spec[q][i]) * w;
        }
        for (int sy = 0; sy < ns; ++sy) {
            auto add = [&](int i, cf x) {
                const float w = 1.f / (s2(sy) * shape(i));
                num[i] += std::conj(x) * o.y[sy][q][i] * o.rot[sy][q][i] * w;
                den[i] += std::norm(x) * w;
            };
            for (size_t i = 0; i < u.pilot.size(); ++i) add(u.pilot[i], cf(phy_.pilot_re[sy][q][i], phy_.pilot_im[sy][q][i]));
            if (!o.xbar.empty())
                for (int i = 0; i < phy_.ndata; ++i) if (phy_.slot[i][0] == q) add(phy_.slot[i][1], cf(o.xbar[sy * phy_.ndata + i], 0));
        }
        float pz = 0, pv = 0, wsum = 0;
        for (int i = 0; i < K; ++i) { const float w = den[i]; pz += std::norm(num[i]) / den[i]; pv += 1; wsum += w; }
        const float g = std::max((pz - pv) / wsum, 0.02f * pz / wsum);   // mean channel power
        solve(q, K, num, den, g, o.h[q], o.herr[q]);
    }

    // h = F w; posterior of w has precision I/g + F^H D F. Inner loops run over the tones.
    void solve(int q, int K, const std::vector<cf>& num, const std::vector<float>& den, float g, std::vector<cf>& h, std::vector<float>& err) const {
        constexpr int KP = Phy::KP, RP = Phy::RP;
        const int r = phy_.rank[q];
        const auto& Fr = phy_.Fr[q]; const auto& Fi = phy_.Fi[q];
        cf A[RP][RP], x[RP]; float dg[RP];
        float nr[KP], ni[KP], dr[KP], di[KP];
        for (int k = 0; k < K; ++k) { nr[k] = num[k].real(); ni[k] = num[k].imag(); }
        for (int i = 0; i < r; ++i) {
            float br = 0, bi = 0;
            for (int k = 0; k < K; ++k) {  // conj(F_ki) * den, conj(F_ki) * num
                dr[k] = Fr[i][k] * den[k]; di[k] = -Fi[i][k] * den[k];
                br += Fr[i][k] * nr[k] + Fi[i][k] * ni[k]; bi += Fr[i][k] * ni[k] - Fi[i][k] * nr[k];
            }
            x[i] = cf(br, bi);
            for (int j = 0; j <= i; ++j) {
                float ar = 0, ai = 0;
                for (int k = 0; k < K; ++k) { ar += dr[k] * Fr[j][k] - di[k] * Fi[j][k]; ai += dr[k] * Fi[j][k] + di[k] * Fr[j][k]; }
                A[i][j] = cf(ar + (i == j ? 1.f / g : 0.f), ai);
            }
        }
        for (int i = 0; i < r; ++i) for (int j = 0; j <= i; ++j) {  // in-place Cholesky, A = L L^H
            cf v = A[i][j];
            for (int k = 0; k < j; ++k) v -= A[i][k] * std::conj(A[j][k]);
            if (i == j) { const float d = std::sqrt(std::max(1e-12f, v.real())); A[i][i] = cf(d, 0); dg[i] = 1.f / d; }
            else A[i][j] = v * dg[j];
        }
        for (int i = 0; i < r; ++i) { cf v = x[i]; for (int k = 0; k < i; ++k) v -= A[i][k] * x[k]; x[i] = v * dg[i]; }
        for (int i = r - 1; i >= 0; --i) { cf v = x[i]; for (int k = i + 1; k < r; ++k) v -= std::conj(A[k][i]) * x[k]; x[i] = v * dg[i]; }
        float hr[KP] = {}, hi[KP] = {}, e[KP] = {}, Ur[RP][KP], Ui[RP][KP];
        for (int i = 0; i < r; ++i) {
            const float xr = x[i].real(), xi = x[i].imag();
            for (int k = 0; k < K; ++k) { hr[k] += Fr[i][k] * xr - Fi[i][k] * xi; hi[k] += Fr[i][k] * xi + Fi[i][k] * xr; }
            float* ur = Ur[i]; float* ui = Ui[i];      // error variance per tone: |L^-1 f^H|^2
            for (int k = 0; k < K; ++k) { ur[k] = Fr[i][k]; ui[k] = -Fi[i][k]; }
            for (int j = 0; j < i; ++j) {
                const float ar = A[i][j].real(), ai = A[i][j].imag();
                for (int k = 0; k < K; ++k) { ur[k] -= ar * Ur[j][k] - ai * Ui[j][k]; ui[k] -= ar * Ui[j][k] + ai * Ur[j][k]; }
            }
            for (int k = 0; k < K; ++k) { ur[k] *= dg[i]; ui[k] *= dg[i]; e[k] += ur[k] * ur[k] + ui[k] * ui[k]; }
        }
        h.resize(K); err.assign(e, e + K);
        for (int k = 0; k < K; ++k) h[k] = cf(hr[k], hi[k]);
    }

    // Residual clock offset / Doppler: one parameter, phase grows with tone frequency and time since the chirp
    void track(Obs& o, bool fine) {
        const int ns = nsyms(o.plen);
        float best = -1e30f, bp = o.ppm;
        const bool known = ppm_n_ >= 3;
        cf z[3][2][Phy::KP] = {};               // correlation with what was sent, by tone
        for (int sy = 0; sy < ns; ++sy)
            for (int q = 0; q < 2; ++q) {
                const auto& u = phy_.sub[q];
                const float iv = 1.f / std::max(1e-12f, o.sig2[sy][q]);
                auto add = [&](int i, cf x) { z[sy][q][i] = std::conj(o.h[q][i] * x) * o.y[sy][q][i] * iv; };
                for (size_t i = 0; i < u.pilot.size(); ++i) add(u.pilot[i], cf(phy_.pilot_re[sy][q][i], phy_.pilot_im[sy][q][i]));
                if (!o.xbar.empty()) for (int i = 0; i < phy_.ndata; ++i) if (phy_.slot[i][0] == q) add(phy_.slot[i][1], cf(o.xbar[sy * phy_.ndata + i], 0));
            }
        const float c0 = known ? ppm_track_ : 0.f, sd = known ? 120.f : 200.f;
        auto metric = [&](float p) {
            float m = 0;
            for (int sy = 0; sy < ns; ++sy) {
                const float a = 2 * kPi / N * 1e-6f * t_sym(sy) * p;   // phase per tone
                const cf w = std::polar(1.f, a);
                for (int q = 0; q < 2; ++q) {
                    cf v = 0;
                    for (int i = phy_.sub[q].K - 1; i >= 0; --i) v = v * w + z[sy][q][i];
                    m += (v * std::polar(1.f, a * phy_.sub[q].k0)).real();
                }
            }
            return 2 * m - 0.5f * (p - c0) * (p - c0) / (sd * sd);
        };
        const float pc = fine ? o.ppm : c0, pw = fine ? 80.f : 600.f;
        for (float p = pc - pw; p <= pc + pw + 1; p += 40) { const float m = metric(p); if (m > best) { best = m; bp = p; } }
        const float l = metric(bp - 20), r = metric(bp + 20), d = l - 2 * best + r;
        if (d < 0) bp += std::max(-20.f, std::min(20.f, 10.f * (l - r) / d));
        set_ppm(o, bp);
    }

    void noise(Obs& o) {  // per symbol and subband, pilots (or all tones) against the model, with the background as prior
        for (int sy = 0; sy < nsyms(o.plen); ++sy)
            for (int q = 0; q < 2; ++q) {
                const auto& u = phy_.sub[q];
                float bgm = 0; for (float v : bg_[q]) bgm += v; bgm /= u.K;
                float acc = 4 * bgm, n = 4;
                auto add = [&](int i, cf x, float w) {
                    const cf yy = o.y[sy][q][i] * o.rot[sy][q][i];
                    const float sh = std::min(30.f, std::max(0.3f, bg_[q][i] / bgm));
                    acc += w * std::max(0.f, std::norm(yy - o.h[q][i] * x)) / sh; n += w;
                };
                for (size_t i = 0; i < u.pilot.size(); ++i) add(u.pilot[i], cf(phy_.pilot_re[sy][q][i], phy_.pilot_im[sy][q][i]), 1);
                if (!o.xbar.empty())
                    for (int i = 0; i < phy_.ndata; ++i) if (phy_.slot[i][0] == q) {
                        const float x = o.xbar[sy * phy_.ndata + i];
                        if (std::fabs(x) > 0.8f) add(phy_.slot[i][1], cf(x > 0 ? 1.f : -1.f, 0), 0.7f);
                    }
                o.sig2[sy][q] = acc / n;
            }
    }

    void llrs(const Obs& o, std::vector<float>& L) const {
        const int l = o.plen == 16;
        for (int sy = 0; sy < nsyms(o.plen); ++sy) {
            float bgm[2] = {0, 0};
            for (int q = 0; q < 2; ++q) { for (float v : bg_[q]) bgm[q] += v; bgm[q] /= phy_.sub[q].K; }
            for (int i = 0; i < phy_.ndata; ++i) {
                const int q = phy_.slot[i][0], k = phy_.slot[i][1], j = sy * phy_.ndata + i;
                const cf yy = o.y[sy][q][k] * o.rot[sy][q][k];
                const float sh = std::min(30.f, std::max(0.3f, bg_[q][k] / bgm[q]));
                float v = 4.f * (std::conj(o.h[q][k]) * yy).real() / (o.sig2[sy][q] * sh + o.herr[q][k]);
                v = std::max(-8.f, std::min(8.f, v));
                L[phy_.map[l][o.c][j]] += phy_.scr[l][o.c][j] ? -v : v;
            }
        }
    }

    bool joint(std::vector<Obs>& v, int plen, Frame& f) {
        ++n_attempts;
        const int l = plen == 16, ninfo = (plen + 2) * 8, cl = phy_.coded_len(plen);
        std::vector<uint8_t> info; std::vector<float> post;
        for (int it = 0; it < max_iters; ++it) {
            std::vector<float> L(cl, 0.f);
            for (auto& o : v) {
                if (it) { for (int q = 0; q < 2; ++q) estimate(o, q); track(o, true); noise(o); }
                llrs(o, L);
            }
            phy_.code.decode(L, ninfo, info, post);
            uint8_t raw[18];
            for (int i = 0; i < plen + 2; ++i) { raw[i] = 0; for (int b = 0; b < 8; ++b) raw[i] = static_cast<uint8_t>((raw[i] << 1) | info[i * 8 + b]); }
            const auto cb = phy_.code.encode(info);
            float qa = 0, qb = 1e-9f;
            for (int i = 0; i < cl; ++i) { qa += cb[i] ? L[i] : -L[i]; qb += std::fabs(L[i]); }
            const float quality = qa / qb;
            if (crc16(raw, plen, phy_.crc_init(plen)) == ((raw[plen] << 8) | raw[plen + 1])) {
                f.quality = quality;
                f.plen = plen; std::memcpy(f.payload, raw, plen);
                f.copies = static_cast<int>(v.size()); f.iters = it + 1; f.start = v[0].s;
                float s[2] = {0, 0}, n[2] = {0, 0};
                for (auto& o : v) for (int q = 0; q < 2; ++q) {
                    for (auto& h : o.h[q]) s[q] += std::norm(h) / phy_.sub[q].K;
                    for (int sy = 0; sy < nsyms(plen); ++sy) n[q] += o.sig2[sy][q] / nsyms(plen);
                }
                auto db = [](float a, float b) { return 10 * std::log10(a / (b + 1e-20f) + 1e-6f); };
                f.snr_db = db(s[0] + s[1], n[0] + n[1]);
                for (int q = 0; q < 2; ++q) f.snr_sub[q] = db(s[q], n[q]);
                if (f.snr_db > 3) { ppm_track_ = ppm_n_ ? 0.8f * ppm_track_ + 0.2f * v[0].ppm : v[0].ppm; ++ppm_n_; }
                return true;
            }
            for (auto& o : v) {  // feed the decoder's beliefs back as extra pilots
                o.xbar.resize(phy_.cap(plen));
                for (int j = 0; j < phy_.cap(plen); ++j) {
                    const float x = std::tanh(0.35f * post[phy_.map[l][o.c][j]]);
                    o.xbar[j] = phy_.scr[l][o.c][j] ? -x : x;
                }
            }
        }
        return false;
    }
};

// ---------------------------------------------------------------- transmit scheduler
// Pulled by the audio callback. Cards pre-empt whatever less urgent frame is on air, so a card never waits for a
// heartbeat or an emote to finish. Heartbeats are dropped when the channel is busy (a late clock sample is useless).
class Transmitter {
public:
    enum Prio { CARD = 0, ACK = 1, MATCH = 2, EMOTE = 3, SYNC = 4, RESEND = 5 };
    explicit Transmitter(int band) : phy_(band) {}
    std::atomic<float>* gain_ptr() { return &gain_; }

    // Order on air: first copy of a card, ACK, repeats and resends of cards, then MATCH, EMOTE, SYNC.
    // An ACK must never wait behind repeats: the peer would resend, and both bands fill up with resends.
    // Repeats go by copy number, not by card: with two cards in quick succession the second one's first repeat comes before
    // the third repeat of the first. `level_db` changes the volume of this frame only.
    bool submit(const uint8_t* p, int plen, int prio, int copies, int level_db = 0) {
        if ((plen != 6 && plen != 16) || prio < 0 || prio > RESEND || copies < 1) return false;
        std::vector<uint8_t> key(p, p + plen);
        {
            std::lock_guard<std::mutex> g(mu_);
            if (prio == SYNC && (cur_.wave || !q_.empty())) return false;
            if (prio == RESEND || prio == MATCH) {  // still on its way out
                if (cur_.wave && cur_.key == key) return false;
                for (const Job& j : q_) if (j.key == key) return false;
            }
        }
        std::shared_ptr<std::vector<float>> w[2];
        for (int c = 0; c < std::min(copies, 2); ++c) w[c] = std::make_shared<std::vector<float>>(phy_.encode(p, plen, c));
        std::lock_guard<std::mutex> g(mu_);
        if (prio == ACK || prio == MATCH)  // a newer ACK confirms what the waiting one does; GO replaces HELLO
            q_.erase(std::remove_if(q_.begin(), q_.end(), [&](const Job& j) { return j.prio == prio; }), q_.end());
        if (prio == MATCH && cur_.wave && cur_.prio == MATCH && fade_ < 0) { fade_ = FADE; stale_ = true; }
        static const int RANK[] = {0, 1, 3, 4, 5, 2};
        const float level = std::pow(10.f, level_db / 20.f);
        for (int c = 0; c < copies; ++c) q_.push_back({w[c & 1], (prio == CARD || prio == ACK) && c ? 2 : RANK[prio], seq_++, prio, key, level, c});
        sort_queue();
        if (cur_.wave && fade_ < 0) {
            // A new card cuts off everything but another card's first copy (and a repeat that is nearly complete);
            // an ACK cuts off only what is less urgent than cards
            const int next = q_.front().rank, left = static_cast<int>(cur_.wave->size()) - pos_;
            if ((next == 0 && cur_.rank > 0 && (cur_.rank > 2 || left > 2400)) || (next < 3 && cur_.rank >= 3)) fade_ = FADE;
        }
        return true;
    }
    // The peer has this frame: drop what is still to come
    void cancel(const uint8_t* p, int plen) {
        const std::vector<uint8_t> key(p, p + plen);
        std::lock_guard<std::mutex> g(mu_);
        q_.erase(std::remove_if(q_.begin(), q_.end(), [&](const Job& j) { return j.key == key; }), q_.end());
        if (cur_.wave && cur_.key == key) { if (fade_ < 0) fade_ = FADE; stale_ = true; }
    }
    // For every block from the microphone. Some phones hear their own speaker so loudly that the microphone clips, and then they
    // are deaf whenever they talk: get quieter. Only peaks that come while we send and not otherwise are ours; the peer or a noisy
    // room can be just as loud, and then less volume would be wrong.
    void mic_block(const float* x, int n) {
        float p = 0;
        for (int i = 0; i < n; ++i) p = std::max(p, std::fabs(x[i]));
        std::lock_guard<std::mutex> g(mu_);
        quiet_for_ = cur_.wave ? 0 : quiet_for_ + n;
        const int k = quiet_for_ < 9600;   // 200 ms: what we sent may still be on its way through the speaker and the room
        peak_[k] = std::max(peak_[k], p); heard_[k] += n;
        if (heard_[0] + heard_[1] < 96000) return;
        if (heard_[0] >= 9600 && heard_[1] >= 9600) {
            hot_ = peak_[1] > 0.6f && peak_[0] < 0.5f * peak_[1] ? hot_ + 1 : 0;
            if (hot_ >= 2) { hot_ = 0; limit_ = std::max(loudest_ * std::max(0.6f, 0.5f / peak_[1]), 0.25f * gain_.load()); }
        }
        peak_[0] = peak_[1] = loudest_ = 0; heard_[0] = heard_[1] = 0;
    }
    float limit() { std::lock_guard<std::mutex> g(mu_); return limit_; }
    void pull(float* out, int n) {
        std::lock_guard<std::mutex> g(mu_);
        const float gain = gain_.load();
        for (int i = 0; i < n; ++i) {
            if (!cur_.wave && wait_ > 0) { --wait_; out[i] = 0; continue; }
            if (!cur_.wave && !q_.empty()) { cur_ = q_.front(); q_.pop_front(); pos_ = 0; fade_ = -1; }
            if (!cur_.wave) { out[i] = 0; continue; }
            const float scale = std::min(gain * cur_.level, limit_);
            loudest_ = std::max(loudest_, scale);
            float v = (*cur_.wave)[pos_++] * scale;
            if (fade_ >= 0) { v *= static_cast<float>(fade_) / FADE; --fade_; }
            out[i] = std::max(-0.95f, std::min(0.95f, v));
            if (pos_ >= static_cast<int>(cur_.wave->size()) || (fade_ == -1 && was_fading_)) {
                const bool cut = was_fading_;
                if (cut && cur_.prio != SYNC && !stale_) { q_.push_back(cur_); sort_queue(); }  // send an interrupted frame again later; SYNC would be stale
                cur_.wave.reset(); wait_ = COPY_GAP; fade_ = -1; was_fading_ = stale_ = false;
                continue;
            }
            was_fading_ = fade_ >= 0;
        }
    }
    bool busy() { std::lock_guard<std::mutex> g(mu_); return cur_.wave || !q_.empty(); }
private:
    static constexpr int FADE = 96;
    struct Job { std::shared_ptr<std::vector<float>> wave; int rank = 9; uint64_t id = 0; int prio = SYNC; std::vector<uint8_t> key; float level = 1.f; int copy = 0; };
    void sort_queue() {
        std::stable_sort(q_.begin(), q_.end(), [](const Job& a, const Job& b) {
            if (a.rank != b.rank) return a.rank < b.rank;
            return a.rank == 2 && a.copy != b.copy ? a.copy < b.copy : a.id < b.id;
        });
    }
    Phy phy_;
    std::mutex mu_;
    std::deque<Job> q_;
    Job cur_;
    int pos_ = 0, fade_ = -1, wait_ = 0;
    bool was_fading_ = false, stale_ = false;
    float limit_ = 0.7f, loudest_ = 0.f;  // gain * level; above 0.7 peaks get cut off, and that noise falls into the band we listen to
    float peak_[2] = {0, 0};              // at the microphone, while we are quiet / while we may hear ourselves
    int heard_[2] = {0, 0}, quiet_for_ = 0, hot_ = 0;
    uint64_t seq_ = 0;
    std::atomic<float> gain_{1.0f};
};

}  // namespace ac
