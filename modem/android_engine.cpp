// Phone side of the link: AAudio <-> modem core <-> UDP to the local game server. Same role as acoustic_bridge.py on the PC.
// Built by build_phone.py into libacoustic_modem.so; Java only starts, stops and displays it (AcousticModemJni.java).
#include <chrono>
#include <sched.h>
#include <cstdio>
#include <climits>
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <thread>

#include "acoustic_core.hpp"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "AcousticEngine", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "AcousticEngine", __VA_ARGS__)

namespace {

constexpr int SR = 48000;

const char* kind(const uint8_t* f, int n) {
    switch (n == 6 ? f[0] >> 5 : f[0]) {
        case 1: return "HELLO"; case 2: return "CARD"; case 3: return "ACK";
        case 4: return "EMOTE"; case 5: return "SYNC"; case 6: return "GO"; default: return "?";
    }
}

class Engine {
public:
    Engine(int role, float gain, int listen_port, int server_port)
        : tx_(role == 1 ? 0 : 1), rx_(role == 1 ? 1 : 0), ring_(RING) {
        tx_.gain_ptr()->store(gain);
        sem_init(&sem_, 0, 0);
        sock_ = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a = addr(listen_port);
        timeval tv{0, 200000};
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        bound_ = bind(sock_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
        server_ = addr(server_port);
    }
    ~Engine() { stop(); close(sock_); sem_destroy(&sem_); }

    bool start() {
        if (!bound_) { LOGW("UDP port is taken"); return false; }
        run_ = true;
        if (!open()) { run_ = false; close_streams(); return false; }
        net_ = std::thread([this] { net_loop(); });
        dec_ = std::thread([this] { decode_loop(); });
        return true;
    }
    void stop() {
        if (!run_.exchange(false)) return;
        sem_post(&sem_);
        if (net_.joinable()) net_.join();
        if (dec_.joinable()) dec_.join();
        close_streams();
    }
    void gain(float g) { tx_.gain_ptr()->store(g); }

    // tx, rx, sync, snr, last type (negative = sent), audio glitches in / out, restarts, worst decoder hop in ms, out latency ms, mic level (peak of the last second, -1 = not yet)
    std::atomic<int> n_tx{0}, n_rx{0}, n_sync{0}, last{0}, lost_in{0}, restarts{0};
    std::atomic<float> snr{0}, hop_ms{0}, latency{0}, mic{-1};
    int xruns() const { AAudioStream* s = out_; return s ? AAudioStream_getXRunCount(s) : 0; }

private:
    static constexpr uint32_t RING = 1 << 15;
    ac::Transmitter tx_;
    ac::Receiver rx_;
    std::vector<float> ring_;
    std::atomic<uint32_t> head_{0}, tail_{0};
    sem_t sem_;
    int sock_ = -1; bool bound_ = false;
    sockaddr_in server_{};
    AAudioStream* out_ = nullptr; AAudioStream* in_ = nullptr;
    int seen_xruns_ = 0;
    std::atomic<bool> run_{false}, broken_{false};
    std::thread net_, dec_;

    static sockaddr_in addr(int port) {
        sockaddr_in a{};
        a.sin_family = AF_INET; a.sin_port = htons(static_cast<uint16_t>(port)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return a;
    }

    static aaudio_data_callback_result_t on_out(AAudioStream* s, void* u, void* data, int32_t n) {
        auto* e = static_cast<Engine*>(u);
        e->tx_.pull(static_cast<float*>(data), n);
        const int x = AAudioStream_getXRunCount(s);   // a glitch destroys the frame on air: allow one more burst of buffer
        if (x > e->seen_xruns_) { e->seen_xruns_ = x; AAudioStream_setBufferSizeInFrames(s, AAudioStream_getBufferSizeInFrames(s) + AAudioStream_getFramesPerBurst(s)); }
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    static aaudio_data_callback_result_t on_in(AAudioStream*, void* u, void* data, int32_t n) {
        auto* e = static_cast<Engine*>(u);
        const float* x = static_cast<const float*>(data);
        const uint32_t h = e->head_.load(std::memory_order_relaxed);
        if (h - e->tail_.load(std::memory_order_acquire) + n > RING) { e->lost_in++; return AAUDIO_CALLBACK_RESULT_CONTINUE; }
        for (int i = 0; i < n; ++i) e->ring_[(h + i) & (RING - 1)] = x[i];
        e->head_.store(h + n, std::memory_order_release);
        sem_post(&e->sem_);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    static void on_error(AAudioStream*, void* u, aaudio_result_t r) {   // e.g. headphones plugged in; streams may not be closed here
        LOGW("audio stream error %s", AAudio_convertResultToText(r));
        static_cast<Engine*>(u)->broken_ = true;
    }

    AAudioStream* open_one(bool input, int preset) {
        AAudioStreamBuilder* b = nullptr;
        if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return nullptr;
        AAudioStreamBuilder_setDirection(b, input ? AAUDIO_DIRECTION_INPUT : AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);  // the game plays sound too
        AAudioStreamBuilder_setSampleRate(b, SR);
        AAudioStreamBuilder_setChannelCount(b, 1);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setDataCallback(b, input ? on_in : on_out, this);
        AAudioStreamBuilder_setErrorCallback(b, on_error, this);
        // API 28, looked up at run time because the app supports 26
        static void* lib = dlopen("libaaudio.so", RTLD_NOW);
        if (input) { if (auto f = reinterpret_cast<void (*)(AAudioStreamBuilder*, int32_t)>(dlsym(lib, "AAudioStreamBuilder_setInputPreset"))) f(b, preset); }
        else {
            if (auto f = reinterpret_cast<void (*)(AAudioStreamBuilder*, int32_t)>(dlsym(lib, "AAudioStreamBuilder_setUsage"))) f(b, 1 /* MEDIA */);
            if (auto f = reinterpret_cast<void (*)(AAudioStreamBuilder*, int32_t)>(dlsym(lib, "AAudioStreamBuilder_setContentType"))) f(b, 4 /* SONIFICATION */);
        }
        AAudioStream* s = nullptr;
        const aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
        AAudioStreamBuilder_delete(b);
        if (r != AAUDIO_OK) { LOGW("open %s: %s", input ? "input" : "output", AAudio_convertResultToText(r)); return nullptr; }
        if (AAudioStream_getSampleRate(s) != SR || AAudioStream_getFormat(s) != AAUDIO_FORMAT_PCM_FLOAT || AAudioStream_getChannelCount(s) != 1) {
            LOGW("unexpected stream format"); AAudioStream_close(s); return nullptr;
        }
        return s;
    }

    bool open() {
        out_ = open_one(false, 0);
        in_ = open_one(true, 9 /* UNPROCESSED */);
        if (!in_) in_ = open_one(true, 6 /* VOICE_RECOGNITION */);
        if (!out_ || !in_) return false;
        seen_xruns_ = 0;
        AAudioStream_setBufferSizeInFrames(out_, 3 * AAudioStream_getFramesPerBurst(out_));
        broken_ = false;
        if (AAudioStream_requestStart(in_) != AAUDIO_OK || AAudioStream_requestStart(out_) != AAUDIO_OK) return false;
        LOGI("audio open: out burst %d buffer %d low-latency %d | in burst %d low-latency %d", AAudioStream_getFramesPerBurst(out_),
             AAudioStream_getBufferSizeInFrames(out_), AAudioStream_getPerformanceMode(out_) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
             AAudioStream_getFramesPerBurst(in_), AAudioStream_getPerformanceMode(in_) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        return true;
    }
    void close_streams() {
        for (AAudioStream** s : {&out_, &in_}) if (*s) { AAudioStream* t = *s; *s = nullptr; AAudioStream_requestStop(t); AAudioStream_close(t); }
    }

    void measure_latency() {
        int64_t frame = 0, when = 0;
        if (!out_ || AAudioStream_getTimestamp(out_, CLOCK_MONOTONIC, &frame, &when) != AAUDIO_OK) return;
        timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        const int64_t now = ts.tv_sec * 1000000000LL + ts.tv_nsec;
        latency = static_cast<float>((AAudioStream_getFramesWritten(out_) - frame) * 1e3 / SR - (now - when) * 1e-6);
    }

    void net_loop() {   // frames from the server; also looks after the audio streams
        pthread_setname_np(pthread_self(), "acoustic-net");
        setpriority(PRIO_PROCESS, gettid(), -10);
        uint8_t d[64];
        int idle = 0;
        while (run_) {
            if (broken_) {
                close_streams();
                restarts++;
                if (!open()) { close_streams(); broken_ = true; usleep(500000); continue; }
            }
            const ssize_t n = recv(sock_, d, sizeof d, 0);
            if (n < 0 && ++idle % 25 == 10) measure_latency();
            if (n != 9 && n != 19) continue;
            const int len = static_cast<int>(n) - 3, prio = d[len], copies = d[len + 1];
            const int level_db = static_cast<int8_t>(d[len + 2]);
            if (!copies) { tx_.cancel(d, len); continue; }   // the peer has confirmed it
            const bool sent = tx_.submit(d, len, prio, std::min(copies, 6), level_db);
            const char* k = kind(d, len);
            if (prio == ac::Transmitter::SYNC) { n_sync++; continue; }
            n_tx++; last = -(len == 6 ? d[0] >> 5 : d[0]);
            LOGI("[AIR TX] %s x%d%s", k, copies, sent ? "" : " (still queued)");
        }
    }

    // A hard frame takes about 40 ms on a typical phone's small cores and 6 ms on its big ones, so stay off the small ones.
    // Android undoes this whenever the app moves between foreground and background, so it is repeated every second.
    static void prefer_big_cores() {
        long freq[CPU_SETSIZE] = {}, lo = LONG_MAX, hi = 0;
        const int n = std::min<int>(CPU_SETSIZE, static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)));
        for (int i = 0; i < n; ++i) {
            char p[80];
            snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
            if (FILE* f = fopen(p, "r")) { if (fscanf(f, "%ld", &freq[i]) != 1) freq[i] = 0; fclose(f); }
            if (freq[i] > 0) { lo = std::min(lo, freq[i]); hi = std::max(hi, freq[i]); }
        }
        if (hi <= lo) return;   // all alike, or not readable: leave it to the system
        cpu_set_t s;
        CPU_ZERO(&s);
        for (int i = 0; i < n; ++i) if (freq[i] > lo) CPU_SET(i, &s);
        sched_setaffinity(0, sizeof s, &s);   // fails while none of them is available to us: no harm
    }

    void decode_loop() {
        pthread_setname_np(pthread_self(), "acoustic-dec");
        setpriority(PRIO_PROCESS, gettid(), -16);
        std::vector<float> buf(ac::HOP);
        float peak = 0;
        int hops = 0;
        double busy_us = 0, busy_n = 0;                    // time spent on the hops that delivered a frame
        std::vector<float> all, low, high;                 // snr of what was heard since the last report
        auto med = [](std::vector<float>& v) { if (v.empty()) return NAN; std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end()); return v[v.size() / 2]; };
        while (run_) {
            sem_wait(&sem_);
            while (run_ && head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_relaxed) >= static_cast<uint32_t>(ac::HOP)) {
                const uint32_t t = tail_.load(std::memory_order_relaxed);
                for (int i = 0; i < ac::HOP; ++i) buf[i] = ring_[(t + i) & (RING - 1)];
                tail_.store(t + ac::HOP, std::memory_order_release);
                for (float v : buf) peak = std::max(peak, std::fabs(v));
                tx_.mic_block(buf.data(), ac::HOP);
                if (++hops % 100 == 0) {
                    mic = peak;
                    prefer_big_cores();
                    if (hops % 3000 == 0) {
                        LOGI("[link] last 30 s: %d frames, snr median %.1f dB, low / high subband %.1f / %.1f dB | decode %.1f ms per frame, worst %.1f ms, on cpu %d | mic peak %.4f, volume limit %.2f, speaker latency %.0f ms, audio glitches in/out %d/%d",
                             static_cast<int>(all.size()), med(all), med(low), med(high), busy_us / std::max(1.0, busy_n) / 1e3, hop_ms.load(), sched_getcpu(), peak, tx_.limit(), latency.load(), lost_in.load(), xruns());
                        all.clear(); low.clear(); high.clear(); busy_us = busy_n = 0; rx_.max_hop_us = 0;
                    }
                    peak = 0;
                }
                const auto t0 = std::chrono::steady_clock::now();
                const std::vector<ac::Frame> heard = rx_.push(buf.data(), ac::HOP);
                if (!heard.empty()) { busy_us += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); ++busy_n; }
                for (const ac::Frame& f : heard) {
                    all.push_back(f.snr_db); low.push_back(f.snr_sub[0]); high.push_back(f.snr_sub[1]);
                    uint8_t d[18];
                    std::memcpy(d, f.payload, f.plen);
                    d[f.plen] = static_cast<uint8_t>(f.copy_index & 3);
                    d[f.plen + 1] = static_cast<uint8_t>(std::max(0.f, std::min(127.f, std::round(f.snr_db) + 64)));
                    sendto(sock_, d, f.plen + 2, 0, reinterpret_cast<const sockaddr*>(&server_), sizeof server_);
                    snr = f.snr_db;
                    const int type = f.plen == 6 ? f.payload[0] >> 5 : f.payload[0];
                    if (type == 5) { n_sync++; continue; }
                    n_rx++; last = type;
                    LOGI("[AIR RX] %s snr=%.1fdB low=%.1f high=%.1f copy %d", kind(f.payload, f.plen), f.snr_db, f.snr_sub[0], f.snr_sub[1], f.copy_index + 1);
                }
                hop_ms = static_cast<float>(rx_.max_hop_us / 1000);
            }
        }
    }
};

std::mutex g_mu;
std::unique_ptr<Engine> g_engine;

}  // namespace

#define JNI(ret, name) extern "C" JNIEXPORT ret JNICALL Java_com_zettabridge_launcher_AcousticModemJni_##name

JNI(jboolean, nativeStart)(JNIEnv*, jclass, jint role, jfloat gain, jint listen_port, jint server_port) {
    std::lock_guard<std::mutex> g(g_mu);
    g_engine.reset();
    g_engine = std::make_unique<Engine>(role, gain, listen_port, server_port);
    if (g_engine->start()) return JNI_TRUE;
    g_engine.reset();
    return JNI_FALSE;
}

JNI(void, nativeStop)(JNIEnv*, jclass) { std::lock_guard<std::mutex> g(g_mu); g_engine.reset(); }
JNI(void, nativeSetGain)(JNIEnv*, jclass, jfloat gain) { std::lock_guard<std::mutex> g(g_mu); if (g_engine) g_engine->gain(gain); }

JNI(jfloatArray, nativeStats)(JNIEnv* env, jclass) {
    std::lock_guard<std::mutex> g(g_mu);
    if (!g_engine) return nullptr;
    const Engine& e = *g_engine;
    const float v[11] = {static_cast<float>(e.n_tx), static_cast<float>(e.n_rx), static_cast<float>(e.n_sync), e.snr, static_cast<float>(e.last),
                         static_cast<float>(e.lost_in), static_cast<float>(e.xruns()), static_cast<float>(e.restarts), e.hop_ms, e.latency, e.mic};
    jfloatArray a = env->NewFloatArray(11);
    env->SetFloatArrayRegion(a, 0, 11, v);
    return a;
}

// For the self-test in HardwareProbe
JNI(jfloatArray, nativeEncode)(JNIEnv* env, jclass, jint band, jbyteArray payload) {
    const int n = env->GetArrayLength(payload);
    if (n != 6 && n != 16) return nullptr;
    uint8_t p[16];
    env->GetByteArrayRegion(payload, 0, n, reinterpret_cast<jbyte*>(p));
    const std::vector<float> w = ac::Phy(band).encode(p, n, 0);
    jfloatArray a = env->NewFloatArray(static_cast<jsize>(w.size()));
    env->SetFloatArrayRegion(a, 0, static_cast<jsize>(w.size()), w.data());
    return a;
}

// SNR in dB with which `payload` is found in a recording, or NaN
JNI(jfloat, nativeFind)(JNIEnv* env, jclass, jint band, jfloatArray rec, jbyteArray payload) {
    std::vector<float> x(env->GetArrayLength(rec) + SR / 4, 0.f);   // the decoder needs a little audio after the frame
    env->GetFloatArrayRegion(rec, 0, env->GetArrayLength(rec), x.data());
    uint8_t p[16];
    const int n = std::min<int>(16, env->GetArrayLength(payload));
    env->GetByteArrayRegion(payload, 0, n, reinterpret_cast<jbyte*>(p));
    ac::Receiver rx(band);
    for (const ac::Frame& f : rx.push(x.data(), static_cast<int>(x.size())))
        if (f.plen == n && !std::memcmp(f.payload, p, n)) return f.snr_db;
    return NAN;
}
