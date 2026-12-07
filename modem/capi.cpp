// C API for the PC side (loaded from Python with ctypes).
#define _USE_MATH_DEFINES
#include <atomic>
#include "acoustic_core.hpp"
#ifdef _WIN32
#define API extern "C" __declspec(dllexport)
#else
#define API extern "C" __attribute__((visibility("default")))
#endif

struct CFrame {
    int32_t plen, copies, iters, copy_index;
    int64_t start, emitted;
    float snr_db, quality, snr_low, snr_high;
    uint8_t payload[16];
};

API int ac_frame_len(int plen) { return ac::frame_len(plen); }
API int ac_copy_spacing(int plen) { return ac::copy_spacing(plen); }
API int ac_encode(int band, const uint8_t* p, int plen, int copy, float* out, int max) {
    static ac::Phy phy[2] = {ac::Phy(0), ac::Phy(1)};
    auto w = phy[band].encode(p, plen, copy);
    if (static_cast<int>(w.size()) > max) return 0;
    std::memcpy(out, w.data(), w.size() * sizeof(float));
    return static_cast<int>(w.size());
}

API void* ac_rx_new(int band) { return new ac::Receiver(band); }
API void ac_rx_free(void* h) { delete static_cast<ac::Receiver*>(h); }
API void ac_rx_config(void* h, float thresh, float pair_thresh, int iters, int combine) {
    auto* r = static_cast<ac::Receiver*>(h);
    r->det_thresh = thresh; r->pair_thresh = pair_thresh; r->max_iters = iters; r->combine = combine != 0;
}
API int ac_rx_push(void* h, const float* x, int n, CFrame* out, int max) {
    auto v = static_cast<ac::Receiver*>(h)->push(x, n);
    int k = 0;
    for (auto& f : v) {
        if (k >= max) break;
        CFrame& o = out[k++];
        o.plen = f.plen; o.copies = f.copies; o.iters = f.iters; o.copy_index = f.copy_index;
        o.start = f.start; o.emitted = f.emitted; o.snr_db = f.snr_db; o.quality = f.quality;
        o.snr_low = f.snr_sub[0]; o.snr_high = f.snr_sub[1];
        std::memcpy(o.payload, f.payload, 16);
    }
    return k;
}
API void ac_rx_stats(void* h, double* out4) {
    auto* r = static_cast<ac::Receiver*>(h);
    out4[0] = static_cast<double>(r->n_cands); out4[1] = static_cast<double>(r->n_attempts);
    out4[2] = 0; out4[3] = r->max_hop_us;
    r->max_hop_us = 0;
}

API void* ac_tx_new(int band) { return new ac::Transmitter(band); }
API void ac_tx_free(void* h) { delete static_cast<ac::Transmitter*>(h); }
API void ac_tx_gain(void* h, float g) { static_cast<ac::Transmitter*>(h)->gain_ptr()->store(g); }
API void ac_tx_mic_block(void* h, const float* x, int n) { static_cast<ac::Transmitter*>(h)->mic_block(x, n); }
API float ac_tx_limit(void* h) { return static_cast<ac::Transmitter*>(h)->limit(); }
API int ac_tx_submit(void* h, const uint8_t* p, int plen, int prio, int copies, int level_db) { return static_cast<ac::Transmitter*>(h)->submit(p, plen, prio, copies, level_db); }
API void ac_tx_cancel(void* h, const uint8_t* p, int plen) { static_cast<ac::Transmitter*>(h)->cancel(p, plen); }
API void ac_tx_pull(void* h, float* out, int n) { static_cast<ac::Transmitter*>(h)->pull(out, n); }

