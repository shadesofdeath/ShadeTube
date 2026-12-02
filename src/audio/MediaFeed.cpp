#include "audio/MediaFeed.h"

#include "audio/Decoder.h"
#include "audio/ProgressiveBuffer.h"
#include "core/Log.h"

#ifdef _WIN32
#include <mfapi.h>
#include <objbase.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace st::audio {

namespace {

constexpr int64_t kHnsPerSecond = 10'000'000;
constexpr int64_t kWavHeader = 44;

#ifdef _WIN32
// COM (MTA) on every thread that reads PCM: Media Foundation's objects are free-threaded, but each calling thread needs
// COM. Uninitialized when the thread ends.
struct ComThread {
    HRESULT hr;
    ComThread() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComThread() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};

void ensureCom() { thread_local ComThread com; }
#else
void ensureCom() {}   // FFmpeg needs no per-thread setup
#endif

void put32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; ++i) s += static_cast<char>((v >> (8 * i)) & 0xFF);
}
void put16(std::string& s, uint16_t v) {
    s += static_cast<char>(v & 0xFF);
    s += static_cast<char>(v >> 8);
}

int16_t toPcm16(float v) {
    if (!(v == v)) v = 0;   // NaN
    const float c = std::clamp(v, -1.f, 1.f);
    return static_cast<int16_t>(std::lround(c * 32767.f));
}

} // namespace

std::string MediaFeed::wavHeader(uint32_t rate, int64_t frames) {
    const int64_t dataBytes = std::min<int64_t>(frames * 4, 0xFFFFFFFFll - 36);
    std::string h;
    h.reserve(kWavHeader);
    h += "RIFF";
    put32(h, static_cast<uint32_t>(36 + dataBytes));
    h += "WAVEfmt ";
    put32(h, 16);
    put16(h, 1);          // PCM
    put16(h, 2);          // stereo
    put32(h, rate);
    put32(h, rate * 4);   // byte rate
    put16(h, 4);          // block align
    put16(h, 16);         // bits
    h += "data";
    put32(h, static_cast<uint32_t>(dataBytes));
    return h;
}

struct MediaFeed::Pcm {
    Decoder dec;
    bool opened = false;
    bool mf = false;            // MFStartup done (balanced in the destructor)
    uint32_t channels = 2;
    int64_t frames = 0;         // the declared length
    std::vector<int16_t> buf;   // decoded stereo frames from `start` on
    int64_t start = 0;
    bool positioned = false;    // `start` is known (false right after a seek, until the first block)
    int64_t seekTarget = 0;
    bool eos = false;
    std::vector<float> scratch;

    int64_t end() const { return start + static_cast<int64_t>(buf.size() / 2); }
    ~Pcm() {
        dec.close();
#ifdef _WIN32
        if (mf) MFShutdown();
#endif
    }
};

MediaFeed::MediaFeed(Source source, Shape shape) : source_(std::move(source)), shape_(shape) {}

MediaFeed::~MediaFeed() {
    cancel();
    {
        std::lock_guard lock(mu_);
        pcm_.reset();
    }
    std::lock_guard lock(bufMu_);
    if (buffer_) buffer_->release();
}

std::shared_ptr<ProgressiveBuffer> MediaFeed::buffer() {
    std::lock_guard lock(bufMu_);
    if (!buffer_) {
        buffer_ = std::make_shared<ProgressiveBuffer>(source_.localPath.empty() ? source_.url : std::string{}, source_.localPath,
                                                      source_.contentLength, nullptr);
        if (source_.localPath.empty() && source_.onComplete) buffer_->setOnComplete(source_.onComplete);
        if (source_.localPath.empty() && !source_.userAgent.empty()) buffer_->setUserAgent(source_.userAgent);
        buffer_->start();
    }
    return buffer_;
}

void MediaFeed::prefetch() { buffer(); }

void MediaFeed::cancel() {
    cancelled_ = true;
    // Not mu_: a read holding it may be blocked in the buffer, which this wakes.
    std::shared_ptr<ProgressiveBuffer> b;
    {
        std::lock_guard lock(bufMu_);
        b = buffer_;
    }
    if (b) b->cancel();
}

bool MediaFeed::expired() const {
    std::lock_guard lock(bufMu_);
    return buffer_ && buffer_->expired();
}

void MediaFeed::setError(std::string e) {
    std::lock_guard lock(bufMu_);
    error_ = std::move(e);
}

std::string MediaFeed::error() const {
    std::lock_guard lock(bufMu_);
    if (!error_.empty()) return error_;
    return buffer_ ? buffer_->errorMessage() : std::string();
}

std::string MediaFeed::contentType() const {
    switch (shape_) {
    case Shape::Wav: return "audio/wav";
    case Shape::L16:
        return "audio/L16;rate=" + std::to_string(rate_.load() ? rate_.load() : 44100) + ";channels=2";
    case Shape::Original: break;
    }
    return source_.mimeType.empty() ? std::string("application/octet-stream") : source_.mimeType;
}

bool MediaFeed::openPcm() {
    auto& p = *pcm_;
    if (p.opened) return true;
    ensureCom();
#ifdef _WIN32
    if (!p.mf) p.mf = SUCCEEDED(MFStartup(MF_VERSION));
#else
    p.mf = true;
#endif
    if (!p.mf) {
        setError("Media Foundation unavailable");
        return false;
    }
    bool unsupported = false;
    const HRESULT hr = p.dec.open(buffer(), source_.mimeType, unsupported);
    if (FAILED(hr)) {
        setError(unsupported ? "unsupported format" : "decoder failed to open");
        return false;
    }
    const uint32_t rate = p.dec.sampleRate() ? p.dec.sampleRate() : 44100;
    p.channels = std::max<uint32_t>(1, p.dec.channels());
    int64_t durationMs = p.dec.durationHns() / 10'000;
    if (durationMs <= 0) durationMs = source_.durationMsHint;
    if (durationMs <= 0) {
        setError("unknown duration");
        return false;
    }
    p.frames = durationMs * rate / 1000;
    rate_ = rate;
    p.opened = true;
    p.start = 0;
    p.positioned = true;
    return true;
}

int64_t MediaFeed::length() {
    if (cancelled_) return -1;
    auto b = buffer();
    if (shape_ == Shape::Original) {
        const int64_t n = b->waitForLength();
        if (n < 0) failed_ = true;
        return n;
    }
    if (b->waitForLength() < 0) {
        failed_ = true;
        return -1;
    }
    std::lock_guard lock(mu_);
    if (!pcm_) pcm_ = std::make_unique<Pcm>();
    if (!openPcm()) {
        failed_ = true;
        ST_LOG_WARN("cast", "media feed: {}", error());
        return -1;
    }
    return (shape_ == Shape::Wav ? kWavHeader : 0) + pcm_->frames * 4;
}

int64_t MediaFeed::read(int64_t offset, uint8_t* dst, size_t size) {
    if (cancelled_ || size == 0) return cancelled_ ? -1 : 0;
    if (shape_ != Shape::Original) return readPcm(offset, dst, size);
    auto b = buffer();
    const int64_t len = b->waitForLength();
    if (len < 0) {
        failed_ = true;
        return -1;
    }
    if (offset >= len) return 0;
    const size_t n = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(size), len - offset));
    for (int attempt = 0; attempt < 3; ++attempt) {
        const auto st = b->read(offset, dst, n);
        if (st == ProgressiveBuffer::ReadStatus::Ok) return static_cast<int64_t>(n);
        if (st != ProgressiveBuffer::ReadStatus::Interrupted) break;
    }
    failed_ = !cancelled_;
    return -1;
}

int64_t MediaFeed::readPcm(int64_t offset, uint8_t* dst, size_t size) {
    if (length() < 0) return -1;
    std::lock_guard lock(mu_);
    auto& p = *pcm_;
    const uint32_t rate = rate_.load();
    const int64_t header = shape_ == Shape::Wav ? kWavHeader : 0;
    const int64_t total = header + p.frames * 4;
    if (offset >= total) return 0;
    size_t done = 0;
    if (offset < header) {
        const std::string h = wavHeader(rate, p.frames);
        const size_t n = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(size), header - offset));
        std::memcpy(dst, h.data() + offset, n);
        done += n;
        offset += static_cast<int64_t>(n);
    }
    // Decodes one block into p.buf (false at the end or on an error).
    auto decodeBlock = [&]() -> bool {
        if (p.eos) return false;
        p.scratch.clear();
        int64_t ts = -1;
        bool formatChanged = false;
        HRESULT hr = S_OK;
        const auto st = p.dec.read(p.scratch, ts, formatChanged, hr);
        if (st == Decoder::Status::EndOfStream) {
            p.eos = true;
            return false;
        }
        if (st == Decoder::Status::Error) {
            p.eos = true;
            ST_LOG_WARN("cast", "media feed: decode error 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }
        const uint32_t ch = std::max<uint32_t>(1, p.dec.channels() ? p.dec.channels() : p.channels);
        if (!p.positioned) {
            p.start = ts >= 0 ? (ts * rate + kHnsPerSecond / 2) / kHnsPerSecond : p.seekTarget;
            p.positioned = true;
            if (p.start > p.seekTarget) {   // the first block begins after the target: silence up to it
                p.buf.assign(static_cast<size_t>(p.start - p.seekTarget) * 2, 0);
                p.start = p.seekTarget;
            }
        }
        const size_t frames = p.scratch.size() / ch;
        p.buf.reserve(p.buf.size() + frames * 2);
        for (size_t f = 0; f < frames; ++f) {
            const float l = p.scratch[f * ch];
            const float r = ch > 1 ? p.scratch[f * ch + 1] : l;
            p.buf.push_back(toPcm16(l));
            p.buf.push_back(toPcm16(r));
        }
        return true;
    };
    while (done < size && offset < total) {
        if (cancelled_) return done ? static_cast<int64_t>(done) : -1;
        const int64_t inData = offset - header;
        const int64_t frame = inData / 4;
        const int sub = static_cast<int>(inData % 4);
        // Where the decoder is: covered, a little ahead (decode on) or elsewhere (seek).
        const bool covered = p.positioned && frame >= p.start && frame < p.end();
        if (!covered) {
            const bool ahead = p.positioned && frame >= p.end() && frame < p.end() + 3 * static_cast<int64_t>(rate);
            if (!ahead && !(p.eos && p.positioned && frame >= p.end())) {
                ensureCom();
                p.buf.clear();
                p.eos = false;
                p.positioned = false;
                p.seekTarget = frame;
                if (FAILED(p.dec.seek(frame * kHnsPerSecond / rate))) {
                    setError("seek failed");
                    failed_ = true;
                    return done ? static_cast<int64_t>(done) : -1;
                }
            }
            ensureCom();
            while (!(p.positioned && frame < p.end()) && decodeBlock()) {
                // Keep about a second behind the read position (a renderer re-reading a little), drop older frames.
                if (p.positioned && frame - p.start > 2 * static_cast<int64_t>(rate)) {
                    const int64_t drop = std::min<int64_t>(frame - p.start - rate, static_cast<int64_t>(p.buf.size() / 2));
                    p.buf.erase(p.buf.begin(), p.buf.begin() + static_cast<ptrdiff_t>(drop * 2));
                    p.start += drop;
                }
            }
            if (!(p.positioned && frame >= p.start && frame < p.end())) {
                // The decoder ended before the declared length: silence (a second at a time) up to it.
                if (!p.positioned) {
                    p.positioned = true;
                    p.start = frame;
                }
                if (frame < p.start) return done ? static_cast<int64_t>(done) : -1;
                const int64_t pad = std::min<int64_t>(p.frames, frame + rate) - p.end();
                if (pad <= 0) break;
                p.buf.insert(p.buf.end(), static_cast<size_t>(pad) * 2, 0);
                if (!(frame >= p.start && frame < p.end())) break;
            }
        }
        const int64_t availBytes = (p.end() - frame) * 4 - sub;
        const size_t n = static_cast<size_t>(std::min<int64_t>({static_cast<int64_t>(size - done), availBytes, total - offset}));
        const auto* bytes = reinterpret_cast<const uint8_t*>(p.buf.data()) + (frame - p.start) * 4 + sub;
        if (shape_ == Shape::Wav) {
            std::memcpy(dst + done, bytes, n);
        } else {   // L16: big-endian samples
            for (size_t k = 0; k < n; ++k) {
                const int64_t at = (frame - p.start) * 4 + sub + static_cast<int64_t>(k);
                const auto* base = reinterpret_cast<const uint8_t*>(p.buf.data());
                dst[done + k] = base[at ^ 1];
            }
        }
        done += n;
        offset += static_cast<int64_t>(n);
        // Frames well behind the read position go (the decoder runs forward).
        const int64_t keepFrom = frame - rate;
        if (keepFrom > p.start) {
            const int64_t drop = std::min<int64_t>(keepFrom - p.start, static_cast<int64_t>(p.buf.size() / 2));
            p.buf.erase(p.buf.begin(), p.buf.begin() + static_cast<ptrdiff_t>(drop * 2));
            p.start += drop;
        }
    }
    return static_cast<int64_t>(done);
}

} // namespace st::audio
