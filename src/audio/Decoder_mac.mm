// Decoder on macOS: built-in XiphDecoder (Ogg/WebM Opus & Vorbis), custom fragmented-MP4 AudioConverter reader
// (YouTube DASH M4A/MP4), and AudioToolbox AudioFile + ExtAudioFile for unfragmented MP3/M4A/FLAC/WAV/AIFF/AAC.
#include "audio/Decoder.h"

#include "audio/ByteStreamView.h"
#include "audio/Fmp4Index.h"
#include "audio/ProgressiveBuffer.h"
#include "audio/Resampler.h"
#include "audio/XiphDecoder.h"
#include "core/Log.h"

#import <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

namespace st::audio {

namespace {

constexpr int64_t kMaxEndTrim = 8192;
constexpr int64_t kPrerollHns = 2'000'000;

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((uint16_t(p[0]) << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }
bool boxIs(const uint8_t* p, const char* name) { return std::memcmp(p, name, 4) == 0; }

AudioFileTypeID hintForMime(const std::string& mime) {
    if (mime == "audio/mpeg" || mime == "audio/mp3") return kAudioFileMP3Type;
    if (mime == "audio/flac" || mime == "audio/x-flac") return kAudioFileFLACType;
    if (mime == "audio/wav" || mime == "audio/x-wav" || mime == "audio/wave") return kAudioFileWAVEType;
    if (mime == "audio/mp4" || mime == "audio/m4a" || mime == "audio/x-m4a") return kAudioFileM4AType;
    if (mime == "audio/aac") return kAudioFileAAC_ADTSType;
    if (mime == "audio/aiff" || mime == "audio/x-aiff") return kAudioFileAIFFType;
    return 0;
}

struct StreamSource {
    std::shared_ptr<ProgressiveBuffer> buffer;
    std::shared_ptr<ByteStreamView> view;
    HRESULT lastIoHr = S_OK;

    int64_t length() const {
        if (!view) return buffer->length();
        const int64_t rawLen = buffer->length();
        if (rawLen < 0) return -1;
        return static_cast<int64_t>(view->head.size()) + std::max<int64_t>(0, rawLen - view->bodyOffset);
    }

    HRESULT readAt(int64_t offset, void* dst, size_t n, size_t* actual = nullptr) {
        if (actual) *actual = 0;
        const int64_t total = length();
        if (total < 0 || offset < 0) {
            lastIoHr = MF_E_NET_READ;
            return lastIoHr;
        }
        if (offset >= total || n == 0) {
            lastIoHr = S_OK;
            return S_OK;
        }
        const size_t want = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(n), total - offset));
        auto* out = static_cast<uint8_t*>(dst);
        size_t done = 0;
        if (view && offset < static_cast<int64_t>(view->head.size())) {
            const size_t headAvail = static_cast<size_t>(static_cast<int64_t>(view->head.size()) - offset);
            const size_t k = std::min(want, headAvail);
            std::memcpy(out, view->head.data() + offset, k);
            out += k;
            done += k;
            offset += static_cast<int64_t>(k);
        }
        if (done < want) {
            const int64_t bufOff = view ? (view->bodyOffset + (offset - static_cast<int64_t>(view->head.size()))) : offset;
            const auto st = buffer->read(bufOff, out, want - done);
            if (st == ProgressiveBuffer::ReadStatus::Interrupted || st == ProgressiveBuffer::ReadStatus::Cancelled) {
                lastIoHr = E_ABORT;
                return lastIoHr;
            }
            if (st != ProgressiveBuffer::ReadStatus::Ok) {
                lastIoHr = MF_E_NET_READ;
                return lastIoHr;
            }
            done = want;
        }
        if (actual) *actual = done;
        lastIoHr = S_OK;
        return S_OK;
    }

    bool readAllBytes(int64_t offset, size_t n, std::vector<uint8_t>& out, HRESULT& hr) {
        out.resize(n);
        size_t got = 0;
        hr = readAt(offset, out.data(), n, &got);
        if (FAILED(hr)) return false;
        if (got < n) {
            hr = E_FAIL;
            return false;
        }
        return true;
    }
};

OSStatus afReadProc(void* inClientData, SInt64 inPosition, UInt32 requestCount, void* buffer, UInt32* actualCount) {
    auto* src = static_cast<StreamSource*>(inClientData);
    *actualCount = 0;
    size_t got = 0;
    const HRESULT hr = src->readAt(inPosition, buffer, requestCount, &got);
    if (hr == E_ABORT) return userCanceledErr;
    if (FAILED(hr)) return ioErr;
    *actualCount = static_cast<UInt32>(got);
    return noErr;
}

SInt64 afGetSizeProc(void* inClientData) {
    auto* src = static_cast<StreamSource*>(inClientData);
    const int64_t len = src->length();
    return len > 0 ? len : 0;
}

// ---- fragmented MP4 parser & reader helpers -------------------------------------------------------------------------

struct BoxHeader {
    int64_t offset = 0;
    int64_t headerSize = 0;
    int64_t size = 0;
    char type[5]{};
};

bool readBoxHeader(StreamSource& src, int64_t pos, int64_t limit, BoxHeader& out, HRESULT& hr) {
    hr = S_OK;
    if (pos + 8 > limit) return false;
    uint8_t hdr[16]{};
    size_t got = 0;
    hr = src.readAt(pos, hdr, 8, &got);
    if (FAILED(hr) || got < 8) return false;
    uint64_t sz = be32(hdr);
    int64_t hsz = 8;
    std::memcpy(out.type, hdr + 4, 4);
    out.type[4] = '\0';
    if (sz == 1) {
        if (pos + 16 > limit) return false;
        hr = src.readAt(pos + 8, hdr + 8, 8, &got);
        if (FAILED(hr) || got < 8) return false;
        sz = be64(hdr + 8);
        hsz = 16;
    } else if (sz == 0) {
        sz = static_cast<uint64_t>(limit - pos);
    }
    if (sz < static_cast<uint64_t>(hsz) || pos + static_cast<int64_t>(sz) > limit) return false;
    out.offset = pos;
    out.headerSize = hsz;
    out.size = static_cast<int64_t>(sz);
    return true;
}

template <class Fn>
void walkMemBoxes(const uint8_t* b, size_t off, size_t end, Fn fn) {
    while (off + 8 <= end) {
        uint64_t sz = be32(b + off);
        size_t hsz = 8;
        if (sz == 1) {
            if (off + 16 > end) return;
            sz = be64(b + off + 8);
            hsz = 16;
        } else if (sz == 0) {
            sz = end - off;
        }
        if (sz < hsz || off + sz > end) return;
        fn(b + off + 4, off + hsz, off + static_cast<size_t>(sz));
        off += static_cast<size_t>(sz);
    }
}

struct Fmp4Sample {
    int64_t offset = 0;
    uint32_t size = 0;
    uint64_t ptsTicks = 0;
    uint32_t durTicks = 0;
};

struct Fmp4Fragment {
    int64_t moofOffset = 0;
    int64_t endOffset = 0;
    uint64_t startTicks = 0;
};

struct Fmp4TrackInfo {
    uint32_t trackId = 0;
    uint32_t mvhdTimescale = 0;
    uint64_t mehdDuration = 0;
    uint32_t mdhdTimescale = 0;
    uint64_t mdhdDuration = 0;
    uint32_t defSampleDuration = 0;
    uint32_t defSampleSize = 0;
    bool fragmented = false;
    bool lossless = false;
    AudioStreamBasicDescription srcAsbd{};
    std::vector<uint8_t> magicCookie;
    std::vector<uint8_t> channelLayoutData;
    int64_t firstFragOffset = 0;
};

bool parseFmp4Moov(const std::vector<uint8_t>& moovBytes, int64_t firstFragOffset, Fmp4TrackInfo& out) {
    const uint8_t* p = moovBytes.data();
    const size_t n = moovBytes.size();
    struct Trex {
        uint32_t id = 0;
        uint32_t defDur = 0;
        uint32_t defSize = 0;
    };
    std::vector<Trex> trexes;
    struct TrackCandidate {
        uint32_t id = 0;
        bool isSound = false;
        uint32_t timescale = 0;
        uint64_t duration = 0;
        bool lossless = false;
        AudioStreamBasicDescription asbd{};
        std::vector<uint8_t> cookie;
        std::vector<uint8_t> layout;
    };
    std::vector<TrackCandidate> tracks;

    walkMemBoxes(p, 8, n, [&](const uint8_t* t, size_t c, size_t e) {
        if (boxIs(t, "mvhd") && e - c >= 20) {
            const uint8_t ver = p[c];
            out.mvhdTimescale = ver == 1 ? (e - c >= 28 ? be32(p + c + 20) : 0) : be32(p + c + 12);
        } else if (boxIs(t, "mvex")) {
            out.fragmented = true;
            walkMemBoxes(p, c, e, [&](const uint8_t* mt, size_t mc, size_t me) {
                if (boxIs(mt, "mehd") && me - mc >= 8) {
                    const uint8_t ver = p[mc];
                    if (ver == 1 && me - mc >= 12) out.mehdDuration = be64(p + mc + 4);
                    else if (ver == 0) out.mehdDuration = be32(p + mc + 4);
                } else if (boxIs(mt, "trex") && me - mc >= 24) {
                    Trex tx;
                    tx.id = be32(p + mc + 4);
                    tx.defDur = be32(p + mc + 12);
                    tx.defSize = be32(p + mc + 16);
                    trexes.push_back(tx);
                }
            });
        } else if (boxIs(t, "trak")) {
            TrackCandidate tc;
            walkMemBoxes(p, c, e, [&](const uint8_t* tt, size_t tkc, size_t tke) {
                if (boxIs(tt, "tkhd") && tke - tkc >= 20) {
                    const uint8_t ver = p[tkc];
                    tc.id = ver == 1 ? (tke - tkc >= 24 ? be32(p + tkc + 20) : 0) : be32(p + tkc + 12);
                } else if (boxIs(tt, "mdia")) {
                    walkMemBoxes(p, tkc, tke, [&](const uint8_t* mdt, size_t mdc, size_t mde) {
                        if (boxIs(mdt, "mdhd") && mde - mdc >= 20) {
                            const uint8_t ver = p[mdc];
                            tc.timescale = ver == 1 ? (mde - mdc >= 28 ? be32(p + mdc + 20) : 0) : be32(p + mdc + 12);
                            tc.duration = ver == 1 ? (mde - mdc >= 32 ? be64(p + mdc + 24) : 0) : be32(p + mdc + 16);
                        } else if (boxIs(mdt, "hdlr") && mde - mdc >= 12) {
                            if (boxIs(p + mdc + 8, "soun")) tc.isSound = true;
                        } else if (boxIs(mdt, "minf")) {
                            walkMemBoxes(p, mdc, mde, [&](const uint8_t* mnt, size_t mnc, size_t mne) {
                                if (!boxIs(mnt, "stbl")) return;
                                walkMemBoxes(p, mnc, mne, [&](const uint8_t* st, size_t sc, size_t se) {
                                    if (!boxIs(st, "stsd") || se - sc < 8) return;
                                    const uint32_t entries = be32(p + sc + 4);
                                    if (entries == 0) return;
                                    walkMemBoxes(p, sc + 8, se, [&](const uint8_t* entType, size_t enc, size_t ene) {
                                        if (!boxIs(entType, "mp4a") && !boxIs(entType, "alac")) return;
                                        if (ene - enc < 28) return;
                                        const uint16_t ver = be16(p + enc + 8);
                                        const uint16_t ch = be16(p + enc + 16);
                                        const uint32_t srFixed = be32(p + enc + 24);
                                        const UInt32 sr = static_cast<UInt32>(srFixed >> 16);
                                        size_t extra = 28;
                                        if (ver == 1) extra += 16;
                                        else if (ver == 2) extra += 36;
                                        if (enc + extra > ene) return;
                                        walkMemBoxes(p, enc + extra, ene, [&](const uint8_t* sub, size_t subc, size_t sube) {
                                            if (boxIs(entType, "mp4a") && boxIs(sub, "esds") && sube - subc > 4) {
                                                const uint8_t* esdsPtr = p + subc + 4;
                                                const UInt32 esdsLen = static_cast<UInt32>(sube - subc - 4);
                                                UInt32 propSz = sizeof(tc.asbd);
                                                if (AudioFormatGetProperty(kAudioFormatProperty_ASBDFromESDS, esdsLen, esdsPtr,
                                                                           &propSz, &tc.asbd) == noErr) {
                                                    tc.cookie.assign(esdsPtr, esdsPtr + esdsLen);
                                                    UInt32 clSz = 0;
                                                    if (AudioFormatGetPropertyInfo(kAudioFormatProperty_ChannelLayoutFromESDS,
                                                                                   esdsLen, esdsPtr, &clSz) == noErr &&
                                                        clSz > 0) {
                                                        tc.layout.resize(clSz);
                                                        if (AudioFormatGetProperty(kAudioFormatProperty_ChannelLayoutFromESDS,
                                                                                   esdsLen, esdsPtr, &clSz,
                                                                                   tc.layout.data()) != noErr) {
                                                            tc.layout.clear();
                                                        }
                                                    }
                                                }
                                            } else if (boxIs(entType, "alac") && boxIs(sub, "alac") && sube - subc > 4) {
                                                tc.lossless = true;
                                                const uint8_t* alacPtr = p + subc + 4;
                                                const UInt32 alacLen = static_cast<UInt32>(sube - subc - 4);
                                                tc.cookie.assign(alacPtr, alacPtr + alacLen);
                                                tc.asbd.mFormatID = kAudioFormatAppleLossless;
                                                tc.asbd.mSampleRate = sr > 0 ? sr : 44100;
                                                tc.asbd.mChannelsPerFrame = ch > 0 ? ch : 2;
                                                tc.asbd.mFramesPerPacket = 4096;
                                                UInt32 propSz = sizeof(tc.asbd);
                                                AudioFormatGetProperty(kAudioFormatProperty_FormatInfo, alacLen, alacPtr,
                                                                       &propSz, &tc.asbd);
                                            }
                                        });
                                        if (tc.asbd.mFormatID == 0 && boxIs(entType, "mp4a")) {
                                            tc.asbd.mFormatID = kAudioFormatMPEG4AAC;
                                            tc.asbd.mSampleRate = sr > 0 ? sr : 44100;
                                            tc.asbd.mChannelsPerFrame = ch > 0 ? ch : 2;
                                            tc.asbd.mFramesPerPacket = 1024;
                                        }
                                    });
                                });
                            });
                        }
                    });
                }
            });
            if (tc.asbd.mFormatID != 0 && tc.timescale > 0) tracks.push_back(std::move(tc));
        }
    });

    if (!out.fragmented || tracks.empty()) return false;
    size_t pick = 0;
    for (size_t i = 0; i < tracks.size(); ++i) {
        if (tracks[i].isSound) {
            pick = i;
            break;
        }
    }
    const auto& tr = tracks[pick];
    out.trackId = tr.id;
    out.mdhdTimescale = tr.timescale;
    out.mdhdDuration = tr.duration;
    out.lossless = tr.lossless;
    out.srcAsbd = tr.asbd;
    out.magicCookie = tr.cookie;
    out.channelLayoutData = tr.layout;
    out.firstFragOffset = firstFragOffset;
    for (const auto& tx : trexes) {
        if (tx.id == out.trackId || trexes.size() == 1) {
            out.defSampleDuration = tx.defDur;
            out.defSampleSize = tx.defSize;
            break;
        }
    }
    return true;
}

bool parseMoof(const Fmp4TrackInfo& info, const uint8_t* moofBytes, size_t moofLen, int64_t moofOffset,
               std::vector<Fmp4Sample>& samples, uint64_t& startTicks) {
    samples.clear();
    startTicks = 0;
    bool foundTrack = false;
    walkMemBoxes(moofBytes, 8, moofLen, [&](const uint8_t* t, size_t c, size_t e) {
        if (!boxIs(t, "traf") || foundTrack) return;
        uint32_t tfhdId = 0;
        uint32_t tfhdFlags = 0;
        int64_t baseDataOffset = moofOffset;
        uint32_t defDur = info.defSampleDuration;
        uint32_t defSize = info.defSampleSize;
        uint64_t tfdt = 0;
        bool hasTfdt = false;
        struct TrunRef {
            size_t c, e;
        };
        std::vector<TrunRef> truns;

        walkMemBoxes(moofBytes, c, e, [&](const uint8_t* tt, size_t tc, size_t te) {
            if (boxIs(tt, "tfhd") && te - tc >= 8) {
                tfhdFlags = be32(moofBytes + tc) & 0x00FFFFFFu;
                tfhdId = be32(moofBytes + tc + 4);
                size_t p = tc + 8;
                if ((tfhdFlags & 0x000001u) && p + 8 <= te) {
                    baseDataOffset = static_cast<int64_t>(be64(moofBytes + p));
                    p += 8;
                }
                if ((tfhdFlags & 0x000002u) && p + 4 <= te) p += 4;
                if ((tfhdFlags & 0x000008u) && p + 4 <= te) {
                    defDur = be32(moofBytes + p);
                    p += 4;
                }
                if ((tfhdFlags & 0x000010u) && p + 4 <= te) {
                    defSize = be32(moofBytes + p);
                    p += 4;
                }
            } else if (boxIs(tt, "tfdt") && te - tc >= 8) {
                hasTfdt = true;
                const uint8_t ver = moofBytes[tc];
                if (ver == 1 && te - tc >= 12) tfdt = be64(moofBytes + tc + 4);
                else tfdt = be32(moofBytes + tc + 4);
            } else if (boxIs(tt, "trun")) {
                truns.push_back({tc, te});
            }
        });

        if (info.trackId != 0 && tfhdId != 0 && tfhdId != info.trackId) return;
        foundTrack = true;
        startTicks = hasTfdt ? tfdt : 0;
        uint64_t curPts = startTicks;
        int64_t curOffset = baseDataOffset;
        for (const auto& tr : truns) {
            if (tr.e - tr.c < 8) continue;
            const uint32_t flags = be32(moofBytes + tr.c) & 0x00FFFFFFu;
            const uint32_t count = be32(moofBytes + tr.c + 4);
            size_t p = tr.c + 8;
            if ((flags & 0x000001u) && p + 4 <= tr.e) {
                const int32_t dataOff = static_cast<int32_t>(be32(moofBytes + p));
                curOffset = baseDataOffset + dataOff;
                p += 4;
            }
            if ((flags & 0x000004u) && p + 4 <= tr.e) p += 4;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t dur = defDur;
                uint32_t sz = defSize;
                if (flags & 0x000100u) {
                    if (p + 4 > tr.e) break;
                    dur = be32(moofBytes + p);
                    p += 4;
                }
                if (flags & 0x000200u) {
                    if (p + 4 > tr.e) break;
                    sz = be32(moofBytes + p);
                    p += 4;
                }
                if (flags & 0x000400u) {
                    if (p + 4 > tr.e) break;
                    p += 4;
                }
                if (flags & 0x000800u) {
                    if (p + 4 > tr.e) break;
                    p += 4;
                }
                if (sz > 0) {
                    samples.push_back({curOffset, sz, curPts, dur});
                    curOffset += sz;
                }
                curPts += dur;
            }
        }
    });
    return foundTrack;
}

struct Fmp4ConvInput {
    std::vector<uint8_t> packet;
    AudioStreamPacketDescription aspd{};
    bool provided = false;
};

constexpr OSStatus kNeedMoreData = 'more';

OSStatus fmp4InputProc(AudioConverterRef, UInt32* ioNumberDataPackets, AudioBufferList* ioData,
                       AudioStreamPacketDescription** outDataPacketDescription, void* inUserData) {
    auto* st = static_cast<Fmp4ConvInput*>(inUserData);
    if (st->provided || st->packet.empty()) {
        // Returning noErr with 0 packets signals permanent EOF to AudioConverter and stalls all subsequent packets.
        *ioNumberDataPackets = 0;
        ioData->mBuffers[0].mData = nullptr;
        ioData->mBuffers[0].mDataByteSize = 0;
        return kNeedMoreData;
    }
    st->provided = true;
    *ioNumberDataPackets = 1;
    ioData->mNumberBuffers = 1;
    ioData->mBuffers[0].mNumberChannels = 0;
    ioData->mBuffers[0].mData = st->packet.data();
    ioData->mBuffers[0].mDataByteSize = static_cast<UInt32>(st->packet.size());
    if (outDataPacketDescription) {
        st->aspd.mStartOffset = 0;
        st->aspd.mVariableFramesInPacket = 0;
        st->aspd.mDataByteSize = static_cast<UInt32>(st->packet.size());
        *outDataPacketDescription = &st->aspd;
    }
    return noErr;
}

}   // namespace

struct Decoder::Ff {
    StreamSource src;

    // Path A: AudioToolbox AudioFile + ExtAudioFile
    AudioFileID af = nullptr;
    ExtAudioFileRef ext = nullptr;
    uint32_t outRate = 0;
    int64_t nextOutFrame = 0;
    int64_t endFrame = -1;
    bool applyMp4EndTrim = false;

    // Path B: Fragmented MP4 + AudioConverter + Resampler
    bool isFmp4 = false;
    Fmp4TrackInfo fmp4;
    AudioConverterRef fmp4Conv = nullptr;
    Resampler resampler;
    std::vector<Fmp4Fragment> frags;
    bool scannedAllFrags = false;
    int64_t nextScanOffset = 0;
    size_t fragIdx = 0;
    std::vector<Fmp4Sample> curSamples;
    size_t sampleIdx = 0;
    int64_t fmp4BaseHns = -1;
    int64_t fmp4ProducedFrames = 0;
    std::vector<float> tmpPcm;
    std::vector<float> resampledPcm;
    bool fmp4InputDone = false;

    ~Ff() {
        if (ext) ExtAudioFileDispose(ext);
        if (af) AudioFileClose(af);
        if (fmp4Conv) AudioConverterDispose(fmp4Conv);
    }

    bool openFmp4(const RatePolicy& rates, HRESULT& hr, bool& unsupported) {
        const int64_t totalLen = src.length();
        if (totalLen <= 0) {
            hr = MF_E_NET_READ;
            return false;
        }
        std::vector<uint8_t> moovBuf;
        int64_t pos = 0;
        bool sawMoov = false;
        int64_t firstFrag = 0;
        while (pos + 8 <= totalLen) {
            BoxHeader bh{};
            if (!readBoxHeader(src, pos, totalLen, bh, hr)) {
                if (FAILED(hr)) return false;
                break;
            }
            if (boxIs(reinterpret_cast<const uint8_t*>(bh.type), "moof") ||
                boxIs(reinterpret_cast<const uint8_t*>(bh.type), "mdat")) {
                firstFrag = pos;
                break;
            }
            if (boxIs(reinterpret_cast<const uint8_t*>(bh.type), "moov")) {
                if (bh.size > (16ll << 20)) {
                    unsupported = true;
                    hr = MF_E_UNSUPPORTED_FORMAT;
                    return false;
                }
                if (!src.readAllBytes(pos, static_cast<size_t>(bh.size), moovBuf, hr)) return false;
                sawMoov = true;
                firstFrag = pos + bh.size;
                pos += bh.size;
                continue;
            }
            firstFrag = pos + bh.size;
            pos += bh.size;
        }
        if (!sawMoov) return false;
        if (!parseFmp4Moov(moovBuf, firstFrag, fmp4)) return false;

        const uint32_t nativeRate = static_cast<uint32_t>(std::max(1.0, fmp4.srcAsbd.mSampleRate));
        const uint32_t target = rates.pick(nativeRate);
        outRate = target ? target : nativeRate;

        AudioStreamBasicDescription pcmAsbd{};
        pcmAsbd.mSampleRate = static_cast<Float64>(nativeRate);
        pcmAsbd.mFormatID = kAudioFormatLinearPCM;
        pcmAsbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        pcmAsbd.mBitsPerChannel = 32;
        pcmAsbd.mChannelsPerFrame = 2;
        pcmAsbd.mFramesPerPacket = 1;
        pcmAsbd.mBytesPerFrame = 2 * sizeof(float);
        pcmAsbd.mBytesPerPacket = pcmAsbd.mBytesPerFrame;

        if (AudioConverterNew(&fmp4.srcAsbd, &pcmAsbd, &fmp4Conv) != noErr || !fmp4Conv) {
            unsupported = true;
            hr = MF_E_TOPO_CODEC_NOT_FOUND;
            return false;
        }
        if (!fmp4.magicCookie.empty()) {
            AudioConverterSetProperty(fmp4Conv, kAudioConverterDecompressionMagicCookie,
                                      static_cast<UInt32>(fmp4.magicCookie.size()), fmp4.magicCookie.data());
        }
        if (!fmp4.channelLayoutData.empty()) {
            AudioConverterSetProperty(fmp4Conv, kAudioConverterInputChannelLayout,
                                      static_cast<UInt32>(fmp4.channelLayoutData.size()), fmp4.channelLayoutData.data());
        }

        isFmp4 = true;
        applyMp4EndTrim = true;
        nextScanOffset = fmp4.firstFragOffset;
        resampler.configure(nativeRate, outRate, 2);
        resampler.reset(0);
        return true;
    }

    bool ensureFragsUntil(uint64_t targetTicks, size_t targetIndex, HRESULT& hr) {
        const int64_t totalLen = src.length();
        while (!scannedAllFrags) {
            if (targetIndex < frags.size() && (targetTicks == UINT64_MAX || frags.back().startTicks > targetTicks)) {
                return true;
            }
            if (nextScanOffset + 8 > totalLen) {
                scannedAllFrags = true;
                break;
            }
            BoxHeader bh{};
            if (!readBoxHeader(src, nextScanOffset, totalLen, bh, hr)) {
                if (FAILED(hr)) return false;
                scannedAllFrags = true;
                break;
            }
            if (!boxIs(reinterpret_cast<const uint8_t*>(bh.type), "moof")) {
                nextScanOffset += bh.size;
                continue;
            }
            std::vector<uint8_t> mbuf;
            if (!src.readAllBytes(nextScanOffset, static_cast<size_t>(bh.size), mbuf, hr)) return false;
            std::vector<Fmp4Sample> tmp;
            uint64_t startTicks = 0;
            if (parseMoof(fmp4, mbuf.data(), mbuf.size(), nextScanOffset, tmp, startTicks)) {
                int64_t endOff = nextScanOffset + bh.size;
                BoxHeader mdatBh{};
                if (endOff + 8 <= totalLen && readBoxHeader(src, endOff, totalLen, mdatBh, hr) &&
                    boxIs(reinterpret_cast<const uint8_t*>(mdatBh.type), "mdat")) {
                    endOff += mdatBh.size;
                } else if (FAILED(hr)) {
                    return false;
                }
                frags.push_back({nextScanOffset, endOff, startTicks});
                nextScanOffset = endOff;
            } else {
                nextScanOffset += bh.size;
            }
        }
        return true;
    }

    bool loadFragment(size_t idx, HRESULT& hr) {
        if (!ensureFragsUntil(UINT64_MAX, idx, hr)) return false;
        if (idx >= frags.size()) {
            fmp4InputDone = true;
            curSamples.clear();
            sampleIdx = 0;
            return true;
        }
        const int64_t off = frags[idx].moofOffset;
        BoxHeader bh{};
        if (!readBoxHeader(src, off, src.length(), bh, hr)) return false;
        std::vector<uint8_t> mbuf;
        if (!src.readAllBytes(off, static_cast<size_t>(bh.size), mbuf, hr)) return false;
        uint64_t dummy = 0;
        parseMoof(fmp4, mbuf.data(), mbuf.size(), off, curSamples, dummy);
        fragIdx = idx;
        sampleIdx = 0;
        return true;
    }
};

Decoder::Decoder() = default;
Decoder::~Decoder() { close(); }

bool Decoder::isOpen() const { return ff_ != nullptr || xiph_ != nullptr; }

float Decoder::tagGainDb() const {
    if (xiph_)
        if (const auto g = xiph_->replayGainDb()) return *g;
    return std::numeric_limits<float>::quiet_NaN();
}

HRESULT Decoder::open(const std::shared_ptr<ProgressiveBuffer>& buffer, const std::string& mimeType, bool& unsupported,
                      const RatePolicy& rates) {
    close();
    unsupported = false;

    // Built-in first: Ogg and WebM / Matroska with Opus or Vorbis.
    HRESULT hr = S_OK;
    if (const XiphDecoder::Kind kind = XiphDecoder::probe(*buffer, hr); kind != XiphDecoder::Kind::None) {
        auto xiph = std::make_unique<XiphDecoder>();
        hr = xiph->open(buffer, kind, rates);
        if (hr == S_OK) {
            sampleRate_ = xiph->sampleRate();
            channels_ = xiph->channels();
            durationHns_ = xiph->durationHns();
            xiph_ = std::move(xiph);
            return S_OK;
        }
        if (hr == E_ABORT || hr == MF_E_NET_READ) return hr;
        if (FAILED(hr)) ST_LOG_WARN("audio", "built-in decoder failed (hr=0x{:08X}); trying AudioToolbox", static_cast<uint32_t>(hr));
    } else if (FAILED(hr)) {
        return hr;
    }

    std::string mime = mimeType.substr(0, mimeType.find(';'));
    while (!mime.empty() && mime.back() == ' ') mime.pop_back();

    editHns_ = 0;
    std::shared_ptr<ByteStreamView> view;
    if (mime.empty() || mime.find("mp4") != std::string::npos || mime.find("m4a") != std::string::npos) {
        const int64_t length = buffer->length();
        std::vector<uint8_t> head(static_cast<size_t>(std::clamp<int64_t>(length, 0, 64 * 1024)));
        const auto status = head.empty() ? ProgressiveBuffer::ReadStatus::Ok : buffer->read(0, head.data(), head.size());
        if (status == ProgressiveBuffer::ReadStatus::Interrupted || status == ProgressiveBuffer::ReadStatus::Cancelled)
            return E_ABORT;
        if (status != ProgressiveBuffer::ReadStatus::Ok) return MF_E_NET_READ;
        if (!head.empty()) {
            if (auto fix = freeFragmentedEditList(head)) {
                view = std::make_shared<ByteStreamView>();
                view->head = std::move(fix->init);
                view->bodyOffset = fix->bodyOffset;
                editHns_ = fix->editUs * 10;
                ST_LOG_INFO("audio", "fragmented MP4 with an edit list ({:.1f} ms): read with the edit list freed",
                            fix->editUs / 1000.0);
            }
        }
    }

    auto ff = std::make_unique<Ff>();
    ff->src.buffer = buffer;
    ff->src.view = view;

    // 1. Check fragmented MP4 first (AudioFileOpenWithCallbacks does not read moof/mdat).
    if (mime.empty() || mime.find("mp4") != std::string::npos || mime.find("m4a") != std::string::npos) {
        hr = S_OK;
        bool fmp4Unsupported = false;
        if (ff->openFmp4(rates, hr, fmp4Unsupported)) {
            sampleRate_ = ff->outRate;
            channels_ = 2;
            uint64_t durTicks = ff->fmp4.mehdDuration;
            uint32_t scale = ff->fmp4.mvhdTimescale ? ff->fmp4.mvhdTimescale : ff->fmp4.mdhdTimescale;
            if (durTicks == 0 && ff->fmp4.mdhdDuration > 0 && ff->fmp4.mdhdTimescale > 0) {
                durTicks = ff->fmp4.mdhdDuration;
                scale = ff->fmp4.mdhdTimescale;
            }
            if (durTicks > 0 && scale > 0) {
                durationHns_ = static_cast<int64_t>(durTicks * 10'000'000ULL / scale);
            } else {
                durationHns_ = 0;
            }
            if (editHns_ > 0) durationHns_ = std::max<int64_t>(0, durationHns_ - editHns_);
            if (durationHns_ > 0) {
                ff->endFrame = (durationHns_ * static_cast<int64_t>(ff->outRate) + 5'000'000) / 10'000'000;
            }
            ff_ = std::move(ff);
            return S_OK;
        }
        if (hr == E_ABORT || hr == MF_E_NET_READ) return hr;
        if (fmp4Unsupported) {
            unsupported = true;
            return hr;
        }
    }

    // 2. Standard AudioToolbox AudioFile + ExtAudioFile.
    const AudioFileTypeID hint = hintForMime(mime);
    OSStatus os = noErr;
    if (hint != 0) {
        os = AudioFileOpenWithCallbacks(&ff->src, afReadProc, nullptr, afGetSizeProc, nullptr, hint, &ff->af);
    }
    if (os != noErr || !ff->af) {
        ff->src.lastIoHr = S_OK;
        os = AudioFileOpenWithCallbacks(&ff->src, afReadProc, nullptr, afGetSizeProc, nullptr, 0, &ff->af);
    }
    if (os != noErr || !ff->af) {
        if (FAILED(ff->src.lastIoHr)) return ff->src.lastIoHr;
        unsupported = true;
        ST_LOG_WARN("audio", "AudioToolbox cannot open {} stream (OSStatus={})", mime.empty() ? "media" : mime, os);
        return MF_E_UNSUPPORTED_FORMAT;
    }

    AudioStreamBasicDescription fileAsbd{};
    UInt32 sz = sizeof(fileAsbd);
    if (AudioFileGetProperty(ff->af, kAudioFilePropertyDataFormat, &sz, &fileAsbd) != noErr || fileAsbd.mSampleRate <= 0) {
        unsupported = true;
        return MF_E_INVALIDMEDIATYPE;
    }

    const uint32_t nativeRate = static_cast<uint32_t>(std::lround(fileAsbd.mSampleRate));
    const uint32_t target = rates.pick(nativeRate);
    ff->outRate = target ? target : nativeRate;
    if (ff->outRate == 0) {
        unsupported = true;
        return MF_E_INVALIDMEDIATYPE;
    }

    if (ExtAudioFileWrapAudioFileID(ff->af, false, &ff->ext) != noErr || !ff->ext) {
        unsupported = true;
        return MF_E_TOPO_CODEC_NOT_FOUND;
    }

    AudioStreamBasicDescription clientAsbd{};
    clientAsbd.mSampleRate = static_cast<Float64>(ff->outRate);
    clientAsbd.mFormatID = kAudioFormatLinearPCM;
    clientAsbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    clientAsbd.mBitsPerChannel = 32;
    clientAsbd.mChannelsPerFrame = 2;
    clientAsbd.mFramesPerPacket = 1;
    clientAsbd.mBytesPerFrame = 2 * sizeof(float);
    clientAsbd.mBytesPerPacket = clientAsbd.mBytesPerFrame;

    if (ExtAudioFileSetProperty(ff->ext, kExtAudioFileProperty_ClientDataFormat, sizeof(clientAsbd), &clientAsbd) != noErr) {
        unsupported = true;
        return MF_E_TOPO_CODEC_NOT_FOUND;
    }

    Float64 estSec = 0;
    sz = sizeof(estSec);
    durationHns_ = 0;
    if (AudioFileGetProperty(ff->af, kAudioFilePropertyEstimatedDuration, &sz, &estSec) == noErr && estSec > 0) {
        durationHns_ = static_cast<int64_t>(estSec * 1e7 + 0.5);
    }
    if (editHns_ > 0) durationHns_ = std::max<int64_t>(0, durationHns_ - editHns_);

    const bool mp4Container = (mime.find("mp4") != std::string::npos || mime.find("m4a") != std::string::npos ||
                               fileAsbd.mFormatID == kAudioFormatMPEG4AAC || fileAsbd.mFormatID == kAudioFormatAppleLossless);
    if (mp4Container && durationHns_ > 0) {
        ff->applyMp4EndTrim = true;
        ff->endFrame = (durationHns_ * static_cast<int64_t>(ff->outRate) + 5'000'000) / 10'000'000;
    }

    sampleRate_ = ff->outRate;
    channels_ = 2;
    ff_ = std::move(ff);
    return S_OK;
}

void Decoder::close() {
    xiph_.reset();
    editHns_ = 0;
    ff_.reset();
}

HRESULT Decoder::seek(int64_t hns) {
    if (xiph_) return xiph_->seek(hns);
    if (!ff_) return MF_E_NOT_INITIALIZED;
    Ff& f = *ff_;
    if (f.isFmp4) {
        const int64_t pre = f.fmp4.lossless ? 0 : kPrerollHns;
        const int64_t fromHns = hns > 0 ? std::max<int64_t>(0, hns - pre) : 0;
        const uint64_t targetTicks = f.fmp4.mdhdTimescale > 0
                                         ? static_cast<uint64_t>((fromHns + (fromHns > 0 ? editHns_ : 0)) *
                                                                 static_cast<int64_t>(f.fmp4.mdhdTimescale) / 10'000'000)
                                         : 0;
        HRESULT hr = S_OK;
        if (!f.ensureFragsUntil(targetTicks, SIZE_MAX, hr)) return hr;
        if (f.frags.empty()) {
            f.fmp4InputDone = true;
            return S_OK;
        }
        size_t chosen = 0;
        for (size_t i = 0; i < f.frags.size(); ++i) {
            if (f.frags[i].startTicks <= targetTicks) chosen = i;
            else break;
        }
        if (!f.loadFragment(chosen, hr)) return hr;
        size_t smp = 0;
        while (smp + 1 < f.curSamples.size() && f.curSamples[smp + 1].ptsTicks <= targetTicks) ++smp;
        if (!f.fmp4.lossless && smp > 0) --smp;   // 1-packet preroll for MDCT overlap
        f.sampleIdx = smp;
        if (f.fmp4Conv) AudioConverterReset(f.fmp4Conv);
        const int64_t startPts = f.sampleIdx < f.curSamples.size() ? static_cast<int64_t>(f.curSamples[f.sampleIdx].ptsTicks) : 0;
        const int64_t startInFrame = (startPts * static_cast<int64_t>(f.resampler.inRate())) /
                                     std::max<int64_t>(1, f.fmp4.mdhdTimescale);
        f.resampler.reset(startInFrame);
        f.fmp4BaseHns = -1;
        f.fmp4ProducedFrames = 0;
        f.fmp4InputDone = f.curSamples.empty();
        return S_OK;
    }

    const int64_t frame = hns > 0 ? (hns * static_cast<int64_t>(f.outRate) + 5'000'000) / 10'000'000 : 0;
    f.src.lastIoHr = S_OK;
    const OSStatus os = ExtAudioFileSeek(f.ext, frame);
    if (FAILED(f.src.lastIoHr)) return f.src.lastIoHr;
    if (os != noErr) return E_FAIL;
    f.nextOutFrame = frame;
    return S_OK;
}

Decoder::Status Decoder::read(std::vector<float>& out, int64_t& timestampHns, bool& formatChanged, HRESULT& hr) {
    timestampHns = -1;
    formatChanged = false;
    if (xiph_) return xiph_->read(out, timestampHns, hr);
    if (!ff_) {
        hr = MF_E_NOT_INITIALIZED;
        return Status::Error;
    }
    Ff& f = *ff_;
    hr = S_OK;
    const size_t old = out.size();

    if (f.isFmp4) {
        int64_t firstHns = -1;
        auto stamp = [&] {
            if (firstHns < 0 && f.fmp4BaseHns >= 0)
                firstHns = f.fmp4BaseHns + f.fmp4ProducedFrames * 10'000'000 / static_cast<int64_t>(f.outRate);
        };
        Status status = Status::Ok;
        for (;;) {
            if (f.sampleIdx >= f.curSamples.size()) {
                if (!f.loadFragment(f.frags.empty() && f.fragIdx == 0 ? 0 : f.fragIdx + 1, hr)) return Status::Error;
                if (f.fmp4InputDone || f.curSamples.empty()) {
                    stamp();
                    f.resampledPcm.clear();
                    f.resampler.flush(f.resampledPcm);
                    if (!f.resampledPcm.empty()) {
                        out.insert(out.end(), f.resampledPcm.begin(), f.resampledPcm.end());
                        f.fmp4ProducedFrames += static_cast<int64_t>(f.resampledPcm.size() / 2);
                    }
                    status = Status::EndOfStream;
                    break;
                }
            }
            const auto& smp = f.curSamples[f.sampleIdx++];
            if (f.fmp4BaseHns < 0) {
                f.fmp4BaseHns = static_cast<int64_t>(smp.ptsTicks) * 10'000'000 /
                                std::max<int64_t>(1, f.fmp4.mdhdTimescale);
                f.fmp4ProducedFrames = 0;
            }
            Fmp4ConvInput in;
            if (!f.src.readAllBytes(smp.offset, smp.size, in.packet, hr)) return Status::Error;
            const UInt32 wantFrames = 4096;
            f.tmpPcm.resize(static_cast<size_t>(wantFrames) * 2);
            AudioBufferList abl{};
            abl.mNumberBuffers = 1;
            abl.mBuffers[0].mNumberChannels = 2;
            abl.mBuffers[0].mDataByteSize = static_cast<UInt32>(f.tmpPcm.size() * sizeof(float));
            abl.mBuffers[0].mData = f.tmpPcm.data();
            UInt32 ioPackets = wantFrames;
            const OSStatus os = AudioConverterFillComplexBuffer(f.fmp4Conv, fmp4InputProc, &in, &ioPackets, &abl, nullptr);
            if (os != noErr && os != kNeedMoreData && ioPackets == 0) {
                hr = E_FAIL;
                return Status::Error;
            }
            if (ioPackets > 0) {
                stamp();
                f.resampledPcm.clear();
                f.resampler.process(f.tmpPcm.data(), ioPackets, f.resampledPcm);
                if (!f.resampledPcm.empty()) {
                    out.insert(out.end(), f.resampledPcm.begin(), f.resampledPcm.end());
                    f.fmp4ProducedFrames += static_cast<int64_t>(f.resampledPcm.size() / 2);
                }
                if (out.size() > old) break;
            }
        }
        if (out.size() > old && firstHns >= 0) {
            timestampHns = firstHns;
            if (editHns_ > 0) {
                int64_t p = firstHns - editHns_;
                const size_t frames = (out.size() - old) / 2;
                if (p < 0) {
                    const size_t drop = std::min<size_t>(
                        frames, static_cast<size_t>((-p * static_cast<int64_t>(sampleRate_) + 5'000'000) / 10'000'000));
                    out.erase(out.begin() + static_cast<ptrdiff_t>(old),
                              out.begin() + static_cast<ptrdiff_t>(old + drop * 2));
                    p = drop < frames ? 0 : -1;
                }
                timestampHns = p;
            }
            if (f.applyMp4EndTrim && f.endFrame >= 0 && out.size() > old && timestampHns >= 0) {
                const int64_t first = (timestampHns * static_cast<int64_t>(sampleRate_) + 5'000'000) / 10'000'000;
                const int64_t frames = static_cast<int64_t>((out.size() - old) / 2);
                const int64_t over = first + frames - f.endFrame;
                if (over > 0 && first + frames - std::max(first, f.endFrame) <= kMaxEndTrim)
                    out.resize(old + static_cast<size_t>(std::max<int64_t>(0, frames - over)) * 2);
            }
            if (out.size() == old) timestampHns = -1;
        }
        return status;
    }

    // Standard ExtAudioFile read
    constexpr UInt32 kReadFrames = 4096;
    out.resize(old + static_cast<size_t>(kReadFrames) * 2);
    AudioBufferList abl{};
    abl.mNumberBuffers = 1;
    abl.mBuffers[0].mNumberChannels = 2;
    abl.mBuffers[0].mDataByteSize = kReadFrames * 2 * sizeof(float);
    abl.mBuffers[0].mData = out.data() + old;
    UInt32 gotFrames = kReadFrames;
    f.src.lastIoHr = S_OK;
    const OSStatus os = ExtAudioFileRead(f.ext, &gotFrames, &abl);
    if (FAILED(f.src.lastIoHr)) {
        out.resize(old);
        hr = f.src.lastIoHr;
        return Status::Error;
    }
    if (os != noErr) {
        out.resize(old);
        hr = E_FAIL;
        return Status::Error;
    }
    out.resize(old + static_cast<size_t>(gotFrames) * 2);
    if (gotFrames == 0) return Status::EndOfStream;

    timestampHns = f.nextOutFrame * 10'000'000 / static_cast<int64_t>(f.outRate);
    f.nextOutFrame += static_cast<int64_t>(gotFrames);
    if (editHns_ > 0) {
        int64_t p = timestampHns - editHns_;
        const size_t frames = gotFrames;
        if (p < 0) {
            const size_t drop = std::min<size_t>(
                frames, static_cast<size_t>((-p * static_cast<int64_t>(sampleRate_) + 5'000'000) / 10'000'000));
            out.erase(out.begin() + static_cast<ptrdiff_t>(old), out.begin() + static_cast<ptrdiff_t>(old + drop * 2));
            p = drop < frames ? 0 : -1;
        }
        timestampHns = p;
    }
    if (f.applyMp4EndTrim && f.endFrame >= 0 && out.size() > old && timestampHns >= 0) {
        const int64_t first = (timestampHns * static_cast<int64_t>(sampleRate_) + 5'000'000) / 10'000'000;
        const int64_t frames = static_cast<int64_t>((out.size() - old) / 2);
        const int64_t over = first + frames - f.endFrame;
        if (over > 0 && first + frames - std::max(first, f.endFrame) <= kMaxEndTrim)
            out.resize(old + static_cast<size_t>(std::max<int64_t>(0, frames - over)) * 2);
    }
    if (out.size() == old) timestampHns = -1;
    return Status::Ok;
}

}   // namespace st::audio
