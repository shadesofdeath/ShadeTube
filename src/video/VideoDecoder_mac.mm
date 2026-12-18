// VideoDecoder on macOS: downloads via audio::ProgressiveBuffer, demuxes ISO BMFF (fragmented YouTube DASH MP4 and
// standard unfragmented MP4) as well as WebM/Matroska (VP9/AV1), decodes on the GPU with VideoToolbox
// (VTDecompressionSession), reorders B-frames in PTS order, and writes BGRA pixels into VideoDecoder::slots_.
#include "video/VideoDecoder.h"

#include "audio/Fmp4Index.h"
#include "audio/Matroska.h"
#include "audio/Platform.h"
#include "audio/ProgressiveBuffer.h"
#include "core/Log.h"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <memory>
#include <vector>

namespace st::video {

namespace {

constexpr int kMaxBadPackets = 50;
constexpr size_t kMaxReorderDepth = 6;

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((uint16_t(p[0]) << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }
bool boxIs(const uint8_t* p, const char* name) { return std::memcmp(p, name, 4) == 0; }

// ---- Random-access ProgressiveBuffer wrapper --------------------------------------------------------------------------

struct StreamSource {
    std::shared_ptr<audio::ProgressiveBuffer> buffer;
    bool ioFailed = false;
    bool ioCancelled = false;

    int64_t length() const { return buffer ? buffer->length() : -1; }

    bool readAt(int64_t offset, void* dst, size_t n, size_t* actual = nullptr) {
        if (actual) *actual = 0;
        const int64_t total = length();
        if (!buffer || total < 0 || offset < 0) {
            ioFailed = true;
            return false;
        }
        if (offset >= total || n == 0) return true;
        const size_t want = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(n), total - offset));
        const auto st = buffer->read(offset, dst, want);
        if (st == audio::ProgressiveBuffer::ReadStatus::Interrupted ||
            st == audio::ProgressiveBuffer::ReadStatus::Cancelled) {
            ioCancelled = true;
            return false;
        }
        if (st != audio::ProgressiveBuffer::ReadStatus::Ok) {
            ioFailed = true;
            return false;
        }
        if (actual) *actual = want;
        return true;
    }

    bool readAll(int64_t offset, size_t n, std::vector<uint8_t>& out) {
        out.resize(n);
        size_t got = 0;
        if (!readAt(offset, out.data(), n, &got) || got < n) {
            out.clear();
            return false;
        }
        return true;
    }
};

class BufferByteReader final : public audio::ByteReader {
public:
    explicit BufferByteReader(StreamSource* src) : src_(src) {}
    int64_t size() const override { return src_->length(); }
    Status read(int64_t offset, void* dst, size_t n) override {
        const int64_t total = size();
        if (total < 0 || offset < 0 || offset + static_cast<int64_t>(n) > total) return Status::End;
        size_t got = 0;
        src_->ioFailed = false;
        src_->ioCancelled = false;
        if (!src_->readAt(offset, dst, n, &got)) {
            return src_->ioCancelled ? Status::Interrupted : Status::Failed;
        }
        return got == n ? Status::Ok : Status::End;
    }

private:
    StreamSource* src_;
};

// ---- ISO BMFF boxes ---------------------------------------------------------------------------------------------------

struct BoxHeader {
    int64_t offset = 0;
    int64_t headerSize = 0;
    int64_t size = 0;
    char type[5]{};
};

bool readBoxHeader(StreamSource& src, int64_t pos, int64_t limit, BoxHeader& out) {
    if (pos + 8 > limit) return false;
    uint8_t hdr[16]{};
    size_t got = 0;
    if (!src.readAt(pos, hdr, 8, &got) || got < 8) return false;
    uint64_t sz = be32(hdr);
    int64_t hsz = 8;
    std::memcpy(out.type, hdr + 4, 4);
    out.type[4] = '\0';
    if (sz == 1) {
        if (pos + 16 > limit) return false;
        if (!src.readAt(pos + 8, hdr + 8, 8, &got) || got < 8) return false;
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

struct Mp4Sample {
    int64_t offset = 0;
    uint32_t size = 0;
    int64_t dtsTicks = 0;
    int64_t ptsTicks = 0;
    uint32_t durTicks = 0;
    bool isSync = true;
};

struct Mp4Fragment {
    int64_t moofOffset = 0;
    int64_t endOffset = 0;
    uint64_t startTicks = 0;
};

struct Mp4TrackInfo {
    uint32_t trackId = 0;
    uint32_t timescale = 0;
    uint64_t duration = 0;
    int64_t editUs = 0;
    bool fragmented = false;
    uint32_t defSampleDuration = 0;
    uint32_t defSampleSize = 0;
    uint32_t defSampleFlags = 0;
    int64_t firstFragOffset = 0;

    CMVideoCodecType codecType = 0;
    std::string codecName;
    int width = 0;
    int height = 0;
    double fps = 0;
    bool bt709 = true;
    bool fullRange = false;
    int colorPrimaries = 0;
    int colorTransfer = 0;
    int colorMatrix = 0;
    std::string atomName;
    std::vector<uint8_t> atomData;

    std::vector<Mp4Sample> staticSamples;
};

bool parseStaticStbl(const uint8_t* p, size_t stblC, size_t stblE, std::vector<Mp4Sample>& outSamples) {
    struct SttsEntry { uint32_t count, delta; };
    struct CttsEntry { uint32_t count; int32_t offset; };
    struct StscEntry { uint32_t firstChunk, samplesPerChunk, descIdx; };

    std::vector<SttsEntry> stts;
    std::vector<CttsEntry> ctts;
    uint8_t cttsVer = 0;
    std::vector<uint32_t> sizes;
    uint32_t fixedSize = 0;
    uint32_t stszCount = 0;
    std::vector<StscEntry> stsc;
    std::vector<int64_t> chunkOffsets;
    std::vector<uint32_t> syncSamples;
    bool hasStss = false;

    walkMemBoxes(p, stblC, stblE, [&](const uint8_t* t, size_t c, size_t e) {
        if (boxIs(t, "stts") && e - c >= 8) {
            const uint32_t n = be32(p + c + 4);
            size_t pos = c + 8;
            for (uint32_t i = 0; i < n && pos + 8 <= e; ++i, pos += 8) {
                stts.push_back({be32(p + pos), be32(p + pos + 4)});
            }
        } else if (boxIs(t, "ctts") && e - c >= 8) {
            cttsVer = p[c];
            const uint32_t n = be32(p + c + 4);
            size_t pos = c + 8;
            for (uint32_t i = 0; i < n && pos + 8 <= e; ++i, pos += 8) {
                const uint32_t cnt = be32(p + pos);
                const int32_t off = (cttsVer == 0) ? static_cast<int32_t>(be32(p + pos + 4))
                                                   : static_cast<int32_t>(be32(p + pos + 4));
                ctts.push_back({cnt, off});
            }
        } else if (boxIs(t, "stsz") && e - c >= 12) {
            fixedSize = be32(p + c + 4);
            stszCount = be32(p + c + 8);
            if (fixedSize == 0) {
                size_t pos = c + 12;
                sizes.reserve(std::min<size_t>(stszCount, (e - pos) / 4));
                for (uint32_t i = 0; i < stszCount && pos + 4 <= e; ++i, pos += 4) {
                    sizes.push_back(be32(p + pos));
                }
            }
        } else if (boxIs(t, "stsc") && e - c >= 8) {
            const uint32_t n = be32(p + c + 4);
            size_t pos = c + 8;
            for (uint32_t i = 0; i < n && pos + 12 <= e; ++i, pos += 12) {
                stsc.push_back({be32(p + pos), be32(p + pos + 4), be32(p + pos + 8)});
            }
        } else if (boxIs(t, "stco") && e - c >= 8) {
            const uint32_t n = be32(p + c + 4);
            size_t pos = c + 8;
            chunkOffsets.reserve(std::min<size_t>(n, (e - pos) / 4));
            for (uint32_t i = 0; i < n && pos + 4 <= e; ++i, pos += 4) {
                chunkOffsets.push_back(static_cast<int64_t>(be32(p + pos)));
            }
        } else if (boxIs(t, "co64") && e - c >= 8) {
            const uint32_t n = be32(p + c + 4);
            size_t pos = c + 8;
            chunkOffsets.reserve(std::min<size_t>(n, (e - pos) / 8));
            for (uint32_t i = 0; i < n && pos + 8 <= e; ++i, pos += 8) {
                chunkOffsets.push_back(static_cast<int64_t>(be64(p + pos)));
            }
        } else if (boxIs(t, "stss") && e - c >= 8) {
            hasStss = true;
            const uint32_t n = be32(p + c + 4);
            size_t pos = c + 8;
            syncSamples.reserve(std::min<size_t>(n, (e - pos) / 4));
            for (uint32_t i = 0; i < n && pos + 4 <= e; ++i, pos += 4) {
                syncSamples.push_back(be32(p + pos));
            }
        }
    });

    if (stszCount == 0 || chunkOffsets.empty() || stsc.empty()) return false;
    outSamples.assign(stszCount, {});

    // Sample sizes
    for (uint32_t i = 0; i < stszCount; ++i) {
        outSamples[i].size = fixedSize ? fixedSize : (i < sizes.size() ? sizes[i] : 0);
        outSamples[i].isSync = !hasStss;
    }

    // Sync samples (1-based indices)
    for (uint32_t s : syncSamples) {
        if (s >= 1 && s <= stszCount) outSamples[s - 1].isSync = true;
    }

    // Sample offsets from stsc + chunkOffsets
    uint32_t sampleIdx = 0;
    for (size_t i = 0; i < stsc.size() && sampleIdx < stszCount; ++i) {
        const uint32_t firstChunk = stsc[i].firstChunk;
        const uint32_t nextFirst = (i + 1 < stsc.size()) ? stsc[i + 1].firstChunk
                                                         : static_cast<uint32_t>(chunkOffsets.size() + 1);
        for (uint32_t ch = firstChunk; ch < nextFirst && ch <= chunkOffsets.size() && sampleIdx < stszCount; ++ch) {
            int64_t off = chunkOffsets[ch - 1];
            for (uint32_t k = 0; k < stsc[i].samplesPerChunk && sampleIdx < stszCount; ++k) {
                outSamples[sampleIdx].offset = off;
                off += outSamples[sampleIdx].size;
                ++sampleIdx;
            }
        }
    }
    if (sampleIdx < stszCount) outSamples.resize(sampleIdx);

    // DTS + duration from stts
    int64_t curDts = 0;
    size_t idx = 0;
    for (const auto& e : stts) {
        for (uint32_t k = 0; k < e.count && idx < outSamples.size(); ++k, ++idx) {
            outSamples[idx].dtsTicks = curDts;
            outSamples[idx].ptsTicks = curDts;
            outSamples[idx].durTicks = e.delta;
            curDts += e.delta;
        }
    }

    // PTS offset from ctts
    idx = 0;
    for (const auto& e : ctts) {
        for (uint32_t k = 0; k < e.count && idx < outSamples.size(); ++k, ++idx) {
            outSamples[idx].ptsTicks = outSamples[idx].dtsTicks + e.offset;
        }
    }
    return !outSamples.empty();
}

bool parseMp4Moov(const std::vector<uint8_t>& moovBytes, int64_t firstFragOffset, Mp4TrackInfo& out) {
    const uint8_t* p = moovBytes.data();
    const size_t n = moovBytes.size();
    struct Trex {
        uint32_t id = 0;
        uint32_t defDur = 0;
        uint32_t defSize = 0;
        uint32_t defFlags = 0;
    };
    std::vector<Trex> trexes;
    std::vector<Mp4TrackInfo> tracks;

    walkMemBoxes(p, 8, n, [&](const uint8_t* t, size_t c, size_t e) {
        if (boxIs(t, "mvex")) {
            out.fragmented = true;
            walkMemBoxes(p, c, e, [&](const uint8_t* mt, size_t mc, size_t me) {
                if (boxIs(mt, "trex") && me - mc >= 24) {
                    Trex tx;
                    tx.id = be32(p + mc + 4);
                    tx.defDur = be32(p + mc + 12);
                    tx.defSize = be32(p + mc + 16);
                    tx.defFlags = be32(p + mc + 20);
                    trexes.push_back(tx);
                }
            });
        } else if (boxIs(t, "trak")) {
            Mp4TrackInfo tc;
            bool isVideo = false;
            int64_t editMediaTime = 0;
            walkMemBoxes(p, c, e, [&](const uint8_t* tt, size_t tkc, size_t tke) {
                if (boxIs(tt, "tkhd") && tke - tkc >= 20) {
                    const uint8_t ver = p[tkc];
                    tc.trackId = ver == 1 ? (tke - tkc >= 24 ? be32(p + tkc + 20) : 0) : be32(p + tkc + 12);
                } else if (boxIs(tt, "edts")) {
                    walkMemBoxes(p, tkc, tke, [&](const uint8_t* et, size_t ec, size_t ee) {
                        if (!boxIs(et, "elst") || ee - ec < 16) return;
                        if (be32(p + ec + 4) == 0) return;
                        if (p[ec] == 1 && ee - ec >= 28) editMediaTime = static_cast<int64_t>(be64(p + ec + 16));
                        else if (p[ec] == 0 && ee - ec >= 20) editMediaTime = static_cast<int32_t>(be32(p + ec + 12));
                    });
                } else if (boxIs(tt, "mdia")) {
                    walkMemBoxes(p, tkc, tke, [&](const uint8_t* mdt, size_t mdc, size_t mde) {
                        if (boxIs(mdt, "mdhd") && mde - mdc >= 20) {
                            const uint8_t ver = p[mdc];
                            tc.timescale = ver == 1 ? (mde - mdc >= 28 ? be32(p + mdc + 20) : 0) : be32(p + mdc + 12);
                            tc.duration = ver == 1 ? (mde - mdc >= 32 ? be64(p + mdc + 24) : 0) : be32(p + mdc + 16);
                        } else if (boxIs(mdt, "hdlr") && mde - mdc >= 12) {
                            if (boxIs(p + mdc + 8, "vide")) isVideo = true;
                        } else if (boxIs(mdt, "minf")) {
                            walkMemBoxes(p, mdc, mde, [&](const uint8_t* mnt, size_t mnc, size_t mne) {
                                if (!boxIs(mnt, "stbl")) return;
                                walkMemBoxes(p, mnc, mne, [&](const uint8_t* st, size_t sc, size_t se) {
                                    if (!boxIs(st, "stsd") || se - sc < 8) return;
                                    if (be32(p + sc + 4) == 0) return;
                                    walkMemBoxes(p, sc + 8, se, [&](const uint8_t* entType, size_t enc, size_t ene) {
                                        if (tc.codecType != 0 || ene - enc < 78) return;
                                        CMVideoCodecType ct = 0;
                                        const char* cname = nullptr;
                                        if (boxIs(entType, "avc1") || boxIs(entType, "avc3")) {
                                            ct = kCMVideoCodecType_H264;
                                            cname = "H.264";
                                        } else if (boxIs(entType, "hvc1") || boxIs(entType, "hev1")) {
                                            ct = kCMVideoCodecType_HEVC;
                                            cname = "HEVC";
                                        } else if (boxIs(entType, "av01")) {
                                            ct = kCMVideoCodecType_AV1;
                                            cname = "AV1";
                                        } else if (boxIs(entType, "vp09")) {
                                            ct = kCMVideoCodecType_VP9;
                                            cname = "VP9";
                                        }
                                        if (ct == 0) return;
                                        tc.codecType = ct;
                                        tc.codecName = cname;
                                        tc.width = be16(p + enc + 24);
                                        tc.height = be16(p + enc + 26);
                                        tc.bt709 = tc.height >= 720;

                                        walkMemBoxes(p, enc + 78, ene, [&](const uint8_t* sub, size_t subc, size_t sube) {
                                            if (boxIs(sub, "avcC") || boxIs(sub, "hvcC") ||
                                                boxIs(sub, "av1C") || boxIs(sub, "vpcC")) {
                                                tc.atomName.assign(reinterpret_cast<const char*>(sub), 4);
                                                tc.atomData.assign(p + subc, p + sube);
                                            } else if (boxIs(sub, "colr") && sube - subc >= 10) {
                                                if (boxIs(p + subc, "nclx") || boxIs(p + subc, "nclc")) {
                                                    tc.colorPrimaries = be16(p + subc + 4);
                                                    tc.colorTransfer = be16(p + subc + 6);
                                                    tc.colorMatrix = be16(p + subc + 8);
                                                    if (tc.colorMatrix == 5 || tc.colorMatrix == 6) tc.bt709 = false;
                                                    else if (tc.colorMatrix == 1 || tc.colorMatrix == 9) tc.bt709 = true;
                                                    if (boxIs(p + subc, "nclx") && sube - subc >= 11) {
                                                        tc.fullRange = (p[subc + 10] & 0x80) != 0;
                                                    }
                                                }
                                            }
                                        });
                                    });
                                });
                                if (!out.fragmented && isVideo) {
                                    parseStaticStbl(p, mnc, mne, tc.staticSamples);
                                }
                            });
                        }
                    });
                }
            });
            if (isVideo && tc.codecType != 0 && tc.timescale > 0 && tc.width > 0 && tc.height > 0) {
                if (editMediaTime > 0) tc.editUs = editMediaTime * 1'000'000 / tc.timescale;
                if (!tc.staticSamples.empty() && tc.staticSamples[0].durTicks > 0) {
                    tc.fps = static_cast<double>(tc.timescale) / tc.staticSamples[0].durTicks;
                }
                tracks.push_back(std::move(tc));
            }
        }
    });

    if (tracks.empty()) return false;
    Mp4TrackInfo chosen = std::move(tracks[0]);
    chosen.fragmented = out.fragmented;
    chosen.firstFragOffset = firstFragOffset;
    if (chosen.fragmented) {
        for (const auto& tx : trexes) {
            if (tx.id == chosen.trackId || trexes.size() == 1) {
                chosen.defSampleDuration = tx.defDur;
                chosen.defSampleSize = tx.defSize;
                chosen.defSampleFlags = tx.defFlags;
                break;
            }
        }
        if (chosen.fps <= 0 && chosen.defSampleDuration > 0 && chosen.timescale > 0) {
            chosen.fps = static_cast<double>(chosen.timescale) / chosen.defSampleDuration;
        }
    }
    out = std::move(chosen);
    return true;
}

bool parseMoof(const Mp4TrackInfo& info, const uint8_t* moofBytes, size_t moofLen, int64_t moofOffset,
               std::vector<Mp4Sample>& samples, uint64_t& startTicks) {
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
        uint32_t defFlags = info.defSampleFlags;
        uint64_t tfdt = 0;
        bool hasTfdt = false;
        struct TrunRef { size_t c, e; };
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
                if ((tfhdFlags & 0x000020u) && p + 4 <= te) {
                    defFlags = be32(moofBytes + p);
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
        int64_t curDts = static_cast<int64_t>(startTicks);
        int64_t curOffset = baseDataOffset;
        for (const auto& tr : truns) {
            if (tr.e - tr.c < 8) continue;
            const uint8_t ver = moofBytes[tr.c];
            const uint32_t flags = be32(moofBytes + tr.c) & 0x00FFFFFFu;
            const uint32_t count = be32(moofBytes + tr.c + 4);
            size_t p = tr.c + 8;
            if ((flags & 0x000001u) && p + 4 <= tr.e) {
                const int32_t dataOff = static_cast<int32_t>(be32(moofBytes + p));
                curOffset = baseDataOffset + dataOff;
                p += 4;
            }
            uint32_t firstFlags = defFlags;
            bool hasFirstFlags = false;
            if ((flags & 0x000004u) && p + 4 <= tr.e) {
                firstFlags = be32(moofBytes + p);
                hasFirstFlags = true;
                p += 4;
            }
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t dur = defDur;
                uint32_t sz = defSize;
                uint32_t sflags = (i == 0 && hasFirstFlags) ? firstFlags : defFlags;
                int64_t ctsOff = 0;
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
                    sflags = be32(moofBytes + p);
                    p += 4;
                }
                if (flags & 0x000800u) {
                    if (p + 4 > tr.e) break;
                    ctsOff = (ver == 0) ? static_cast<int64_t>(be32(moofBytes + p))
                                        : static_cast<int64_t>(static_cast<int32_t>(be32(moofBytes + p)));
                    p += 4;
                }
                if (sz > 0) {
                    const bool sync = (sflags & 0x00010000u) == 0;
                    samples.push_back({curOffset, sz, curDts, curDts + ctsOff, dur, sync});
                    curOffset += sz;
                }
                curDts += dur;
            }
        }
    });
    return foundTrack;
}

// ---- Minimal Matroska / WebM Video Demuxer ----------------------------------------------------------------------------

class MkvVideoDemuxer {
public:
    struct VideoTrack {
        uint64_t number = 0;
        CMVideoCodecType codecType = 0;
        std::string codecName;
        int width = 0;
        int height = 0;
        int64_t defaultDurNs = 0;
        bool bt709 = true;
        bool fullRange = false;
        std::vector<uint8_t> vpcC;
        std::vector<uint8_t> av1C;
        std::vector<uint8_t> avcC;
    };

    struct Frame {
        std::vector<uint8_t> data;
        int64_t ptsUs = 0;
        int64_t durUs = 33'333;
        bool isKey = false;
    };

    bool open(audio::ByteReader& reader) {
        r_ = &reader;
        fileSize_ = r_->size();
        if (fileSize_ < 16) return false;

        Element ebml;
        if (!readHdr(0, fileSize_, ebml) || ebml.id != 0x1A45DFA3u) return false;
        int64_t pos = ebml.end(fileSize_);

        Element seg;
        bool foundSeg = false;
        while (pos < fileSize_) {
            Element e;
            if (!readHdr(pos, fileSize_, e)) return false;
            if (e.id == 0x18538067u) {
                seg = e;
                foundSeg = true;
                break;
            }
            if (e.size < 0) return false;
            pos = e.end(fileSize_);
        }
        if (!foundSeg) return false;
        segData_ = seg.content;
        segEnd_ = seg.end(fileSize_);

        pos = segData_;
        while (pos < segEnd_) {
            Element e;
            if (!readHdr(pos, segEnd_, e)) break;
            if (e.id == 0x114D9B74u) parseSeekHead(e);
            else if (e.id == 0x1549A966u) parseInfo(e);
            else if (e.id == 0x1654AE6Bu) parseTracks(e);
            else if (e.id == 0x1C53BB6Bu && !cuesRead_) parseCues(e.start);
            else if (e.id == 0x1F43B675u) {
                firstCluster_ = e.start;
                break;
            }
            if (e.size < 0) break;
            pos = e.end(segEnd_);
        }
        if (track_.codecType == 0 || track_.width <= 0 || track_.height <= 0 || firstCluster_ < 0) return false;
        pos_ = firstCluster_;
        inCluster_ = false;
        return true;
    }

    const VideoTrack& track() const { return track_; }

    bool seek(int64_t targetUs) {
        if (cuesPos_ >= 0 && !cuesRead_) parseCues(cuesPos_);
        const int64_t targetNs = std::max<int64_t>(0, targetUs) * 1000;
        int64_t dst = firstCluster_;
        if (!cues_.empty()) {
            auto it = std::upper_bound(cues_.begin(), cues_.end(), targetNs,
                                       [](int64_t t, const auto& c) { return t < c.first; });
            if (it != cues_.begin()) --it;
            dst = it->second;
        }
        pos_ = std::max(firstCluster_, dst);
        inCluster_ = false;
        queued_.clear();
        return true;
    }

    // 1 = frame produced, 0 = EOF, -1 = read error / interrupted
    int next(Frame& out) {
        for (;;) {
            if (!queued_.empty()) {
                out = std::move(queued_.front());
                queued_.pop_front();
                return 1;
            }
            if (!inCluster_) {
                while (pos_ < segEnd_) {
                    Element e;
                    if (!readHdr(pos_, segEnd_, e)) return ioInterrupted_ ? -1 : 0;
                    if (e.id == 0x1F43B675u) {
                        inCluster_ = true;
                        clusterEnd_ = e.end(segEnd_);
                        clusterTime_ = 0;
                        pos_ = e.content;
                        break;
                    }
                    if (e.size < 0) return 0;
                    pos_ = e.end(segEnd_);
                }
                if (!inCluster_) return 0;
            }
            if (pos_ >= clusterEnd_) {
                inCluster_ = false;
                continue;
            }
            Element e;
            if (!readHdr(pos_, clusterEnd_, e)) {
                if (ioInterrupted_) return -1;
                inCluster_ = false;
                continue;
            }
            pos_ = e.end(clusterEnd_);
            if (e.id == 0xE7u) {
                uint64_t tc = 0;
                if (readUint(e, tc)) clusterTime_ = static_cast<int64_t>(tc);
            } else if (e.id == 0xA3u) {
                if (!parseBlock(e, 0)) return -1;
            } else if (e.id == 0xA0u) {
                int64_t blockDur = 0;
                Element blk{};
                bool hasBlk = false;
                int64_t bpos = e.content;
                const int64_t bend = e.end(clusterEnd_);
                while (bpos < bend) {
                    Element sub;
                    if (!readHdr(bpos, bend, sub)) break;
                    if (sub.id == 0xA1u) {
                        blk = sub;
                        hasBlk = true;
                    } else if (sub.id == 0x9Bu) {
                        uint64_t d = 0;
                        if (readUint(sub, d)) blockDur = static_cast<int64_t>(d);
                    }
                    bpos = sub.end(bend);
                }
                if (hasBlk && !parseBlock(blk, blockDur)) return -1;
            }
        }
    }

private:
    struct Element {
        uint32_t id = 0;
        int64_t start = 0, content = 0, size = -1;
        int64_t end(int64_t limit) const { return size < 0 ? limit : std::min(limit, content + size); }
    };

    bool readBytes(int64_t off, size_t n, std::vector<uint8_t>& out) {
        out.resize(n);
        const auto st = r_->read(off, out.data(), n);
        if (st == audio::ByteReader::Status::Interrupted || st == audio::ByteReader::Status::Failed) {
            ioInterrupted_ = true;
            return false;
        }
        return st == audio::ByteReader::Status::Ok;
    }

    static bool decodeVint(const uint8_t* b, size_t avail, bool maskLeader, uint64_t& val, size_t& len) {
        if (avail == 0 || b[0] == 0) return false;
        int width = 1;
        uint8_t m = 0x80;
        while ((b[0] & m) == 0) {
            m >>= 1;
            ++width;
            if (width > 8) return false;
        }
        if (avail < static_cast<size_t>(width)) return false;
        uint64_t v = maskLeader ? (b[0] & (m - 1)) : b[0];
        for (int i = 1; i < width; ++i) v = (v << 8) | b[i];
        val = v;
        len = static_cast<size_t>(width);
        return true;
    }

    bool readHdr(int64_t pos, int64_t limit, Element& out) {
        if (pos + 2 > limit) return false;
        uint8_t buf[16]{};
        const size_t want = static_cast<size_t>(std::min<int64_t>(16, limit - pos));
        const auto st = r_->read(pos, buf, want);
        if (st != audio::ByteReader::Status::Ok) {
            if (st != audio::ByteReader::Status::End) ioInterrupted_ = true;
            return false;
        }
        uint64_t id = 0, sz = 0;
        size_t idLen = 0, szLen = 0;
        if (!decodeVint(buf, want, false, id, idLen)) return false;
        if (idLen > 4 || !decodeVint(buf + idLen, want - idLen, true, sz, szLen)) return false;
        const uint64_t allOnes = (szLen == 8) ? 0x00FFFFFFFFFFFFFFull : ((1ull << (7 * szLen)) - 1);
        out.id = static_cast<uint32_t>(id);
        out.start = pos;
        out.content = pos + static_cast<int64_t>(idLen + szLen);
        out.size = (sz == allOnes) ? -1 : static_cast<int64_t>(sz);
        return true;
    }

    bool readUint(const Element& e, uint64_t& v) {
        if (e.size < 0 || e.size > 8) return false;
        std::vector<uint8_t> b;
        if (!readBytes(e.content, static_cast<size_t>(e.size), b)) return false;
        v = 0;
        for (uint8_t x : b) v = (v << 8) | x;
        return true;
    }

    void parseInfo(const Element& e) {
        int64_t pos = e.content;
        const int64_t end = e.end(segEnd_);
        while (pos < end) {
            Element sub;
            if (!readHdr(pos, end, sub)) break;
            if (sub.id == 0x2AD7B1u) {
                uint64_t sc = 0;
                if (readUint(sub, sc) && sc > 0) scale_ = sc;
            }
            pos = sub.end(end);
        }
    }

    void parseSeekHead(const Element& e) {
        int64_t pos = e.content;
        const int64_t end = e.end(segEnd_);
        while (pos < end) {
            Element sub;
            if (!readHdr(pos, end, sub)) break;
            if (sub.id == 0x4DBBu) {
                uint32_t sid = 0;
                int64_t spos = -1;
                int64_t p = sub.content;
                const int64_t se = sub.end(end);
                while (p < se) {
                    Element f;
                    if (!readHdr(p, se, f)) break;
                    if (f.id == 0x53ABu) {
                        uint64_t v = 0;
                        if (readUint(f, v)) sid = static_cast<uint32_t>(v);
                    } else if (f.id == 0x53ACu) {
                        uint64_t v = 0;
                        if (readUint(f, v)) spos = segData_ + static_cast<int64_t>(v);
                    }
                    p = f.end(se);
                }
                if (sid == 0x1C53BB6Bu && spos > 0) cuesPos_ = spos;
            }
            pos = sub.end(end);
        }
    }

    void parseTracks(const Element& e) {
        int64_t pos = e.content;
        const int64_t end = e.end(segEnd_);
        while (pos < end) {
            Element entry;
            if (!readHdr(pos, end, entry)) break;
            if (entry.id == 0xAEu && track_.codecType == 0) {
                VideoTrack t;
                uint64_t trackType = 0;
                std::string codecId;
                std::vector<uint8_t> priv;
                int colorMatrix = 0, colorPrimaries = 0, colorTransfer = 0, colorRange = 0;

                int64_t p = entry.content;
                const int64_t te = entry.end(end);
                while (p < te) {
                    Element f;
                    if (!readHdr(p, te, f)) break;
                    if (f.id == 0xD7u) readUint(f, t.number);
                    else if (f.id == 0x83u) readUint(f, trackType);
                    else if (f.id == 0x23E383u) {
                        uint64_t d = 0;
                        if (readUint(f, d)) t.defaultDurNs = static_cast<int64_t>(d);
                    } else if (f.id == 0x86u && f.size > 0 && f.size < 256) {
                        std::vector<uint8_t> b;
                        if (readBytes(f.content, static_cast<size_t>(f.size), b)) codecId.assign(b.begin(), b.end());
                    } else if (f.id == 0x63A2u && f.size > 0 && f.size < 65536) {
                        readBytes(f.content, static_cast<size_t>(f.size), priv);
                    } else if (f.id == 0xE0u) {
                        int64_t vp = f.content;
                        const int64_t ve = f.end(te);
                        while (vp < ve) {
                            Element vf;
                            if (!readHdr(vp, ve, vf)) break;
                            if (vf.id == 0xB0u) {
                                uint64_t w = 0;
                                if (readUint(vf, w)) t.width = static_cast<int>(w);
                            } else if (vf.id == 0xBAu) {
                                uint64_t h = 0;
                                if (readUint(vf, h)) t.height = static_cast<int>(h);
                            } else if (vf.id == 0x55B0u) {
                                int64_t cp = vf.content;
                                const int64_t ce = vf.end(ve);
                                while (cp < ce) {
                                    Element cf;
                                    if (!readHdr(cp, ce, cf)) break;
                                    uint64_t val = 0;
                                    if (cf.id == 0x55B1u && readUint(cf, val)) colorMatrix = static_cast<int>(val);
                                    else if (cf.id == 0x55B9u && readUint(cf, val)) colorRange = static_cast<int>(val);
                                    else if (cf.id == 0x55BAu && readUint(cf, val)) colorTransfer = static_cast<int>(val);
                                    else if (cf.id == 0x55BBu && readUint(cf, val)) colorPrimaries = static_cast<int>(val);
                                    cp = cf.end(ce);
                                }
                            }
                            vp = vf.end(ve);
                        }
                    }
                    p = f.end(te);
                }

                if (trackType == 1 && t.width > 0 && t.height > 0) {
                    t.fullRange = (colorRange == 2);
                    t.bt709 = (colorMatrix == 5 || colorMatrix == 6) ? false : (colorMatrix == 1 || colorMatrix == 9 || t.height >= 720);
                    if (codecId == "V_VP9") {
                        t.codecType = kCMVideoCodecType_VP9;
                        t.codecName = "VP9";
                        uint8_t profile = 0, level = 31, bitDepth = 8, chroma = 1;
                        for (size_t i = 0; i + 3 <= priv.size();) {
                            const uint8_t tag = priv[i];
                            const uint8_t len = priv[i + 1];
                            if (i + 2 + len > priv.size()) break;
                            if (tag == 1 && len >= 1) profile = priv[i + 2];
                            else if (tag == 2 && len >= 1) level = priv[i + 2];
                            else if (tag == 3 && len >= 1) bitDepth = priv[i + 2];
                            else if (tag == 4 && len >= 1) chroma = priv[i + 2];
                            i += 2 + len;
                        }
                        t.vpcC = {
                            1, 0, 0, 0,
                            profile,
                            level,
                            static_cast<uint8_t>(((bitDepth & 0x0F) << 4) | ((chroma & 0x07) << 1) | (t.fullRange ? 1 : 0)),
                            static_cast<uint8_t>(colorPrimaries ? colorPrimaries : 1),
                            static_cast<uint8_t>(colorTransfer ? colorTransfer : 1),
                            static_cast<uint8_t>(colorMatrix ? colorMatrix : (t.bt709 ? 1 : 6)),
                            0, 0
                        };
                        track_ = std::move(t);
                    } else if (codecId == "V_AV1") {
                        t.codecType = kCMVideoCodecType_AV1;
                        t.codecName = "AV1";
                        t.av1C = !priv.empty() ? std::move(priv) : std::vector<uint8_t>{0x81, 0x04, 0x0C, 0x00};
                        track_ = std::move(t);
                    } else if (codecId == "V_MPEG4/ISO/AVC" && !priv.empty()) {
                        t.codecType = kCMVideoCodecType_H264;
                        t.codecName = "H.264";
                        t.avcC = std::move(priv);
                        track_ = std::move(t);
                    }
                }
            }
            pos = entry.end(end);
        }
    }

    void parseCues(int64_t pos) {
        cuesRead_ = true;
        Element cues;
        if (!readHdr(pos, segEnd_, cues) || cues.id != 0x1C53BB6Bu) return;
        int64_t p = cues.content;
        const int64_t end = cues.end(segEnd_);
        while (p < end) {
            Element pt;
            if (!readHdr(p, end, pt)) break;
            if (pt.id == 0xBBu) {
                uint64_t timeUnits = 0;
                uint64_t cueTrack = 0;
                int64_t clusterRel = -1;
                int64_t cp = pt.content;
                const int64_t pe = pt.end(end);
                while (cp < pe) {
                    Element f;
                    if (!readHdr(cp, pe, f)) break;
                    if (f.id == 0xB3u) readUint(f, timeUnits);
                    else if (f.id == 0xB7u) {
                        int64_t tp = f.content;
                        const int64_t tpe = f.end(pe);
                        while (tp < tpe) {
                            Element tf;
                            if (!readHdr(tp, tpe, tf)) break;
                            if (tf.id == 0xF7u) readUint(tf, cueTrack);
                            else if (tf.id == 0xF1u) {
                                uint64_t v = 0;
                                if (readUint(tf, v)) clusterRel = static_cast<int64_t>(v);
                            }
                            tp = tf.end(tpe);
                        }
                    }
                    cp = f.end(pe);
                }
                if (clusterRel >= 0 && (track_.number == 0 || cueTrack == 0 || cueTrack == track_.number)) {
                    cues_.push_back({static_cast<int64_t>(timeUnits * scale_), segData_ + clusterRel});
                }
            }
            p = pt.end(end);
        }
        std::sort(cues_.begin(), cues_.end());
    }

    bool parseBlock(const Element& e, int64_t blockDurUnits) {
        if (e.size < 4 || e.size > 32 * 1024 * 1024) return true;
        std::vector<uint8_t> b;
        if (!readBytes(e.content, static_cast<size_t>(e.size), b)) return false;
        uint64_t tn = 0;
        size_t p = 0;
        if (!decodeVint(b.data(), b.size(), true, tn, p)) return true;
        if (tn != track_.number || p + 3 > b.size()) return true;
        const int16_t relTc = static_cast<int16_t>((uint16_t(b[p]) << 8) | b[p + 1]);
        const uint8_t flags = b[p + 2];
        p += 3;
        const bool key = (flags & 0x80) != 0;
        const uint8_t lacing = (flags >> 1) & 0x03;
        const int64_t ptsUs = (clusterTime_ + relTc) * static_cast<int64_t>(scale_) / 1000;
        const int64_t durUs = blockDurUnits > 0
            ? blockDurUnits * static_cast<int64_t>(scale_) / 1000
            : (track_.defaultDurNs > 0 ? track_.defaultDurNs / 1000 : 33'333);

        if (lacing == 0) {
            if (p < b.size()) {
                Frame fr;
                fr.data.assign(b.begin() + static_cast<ptrdiff_t>(p), b.end());
                fr.ptsUs = ptsUs;
                fr.durUs = durUs;
                fr.isKey = key;
                queued_.push_back(std::move(fr));
            }
            return true;
        }
        // Minimal lacing support if encountered
        if (p >= b.size()) return true;
        const size_t count = b[p++] + 1;
        std::vector<size_t> sizes(count, 0);
        if (lacing == 1) {
            size_t sum = 0;
            for (size_t i = 0; i + 1 < count; ++i) {
                size_t sz = 0;
                while (p < b.size()) {
                    const uint8_t x = b[p++];
                    sz += x;
                    if (x < 255) break;
                }
                sizes[i] = sz;
                sum += sz;
            }
            sizes[count - 1] = b.size() > p + sum ? (b.size() - p - sum) : 0;
        } else if (lacing == 2) {
            const size_t sz = (b.size() - p) / count;
            std::fill(sizes.begin(), sizes.end(), sz);
        } else {
            return true;
        }
        for (size_t i = 0; i < count && p < b.size(); ++i) {
            const size_t take = std::min(sizes[i], b.size() - p);
            if (take > 0) {
                Frame fr;
                fr.data.assign(b.begin() + static_cast<ptrdiff_t>(p), b.begin() + static_cast<ptrdiff_t>(p + take));
                fr.ptsUs = ptsUs + static_cast<int64_t>(i) * durUs;
                fr.durUs = durUs;
                fr.isKey = key && i == 0;
                queued_.push_back(std::move(fr));
            }
            p += take;
        }
        return true;
    }

    audio::ByteReader* r_ = nullptr;
    bool ioInterrupted_ = false;
    int64_t fileSize_ = 0;
    int64_t segData_ = 0, segEnd_ = 0;
    uint64_t scale_ = 1'000'000;
    VideoTrack track_;
    int64_t firstCluster_ = -1;
    int64_t cuesPos_ = -1;
    bool cuesRead_ = false;
    std::vector<std::pair<int64_t, int64_t>> cues_;

    int64_t pos_ = 0;
    bool inCluster_ = false;
    int64_t clusterEnd_ = 0;
    int64_t clusterTime_ = 0;
    std::deque<Frame> queued_;
};

// ---- VideoToolbox Helpers ---------------------------------------------------------------------------------------------

struct ReorderFrame {
    int64_t ptsUs = 0;
    int64_t durUs = 0;
    CVPixelBufferRef pb = nullptr;
};

struct VtCallbackState {
    std::vector<ReorderFrame> frames;
    int64_t pendingDurUs = 33'333;
    OSStatus lastErr = noErr;

    void clear() {
        for (auto& f : frames) {
            if (f.pb) CVPixelBufferRelease(f.pb);
        }
        frames.clear();
    }
};

void vtOutputCallback(void* refCon, void* /*srcRef*/, OSStatus status, VTDecodeInfoFlags /*flags*/,
                      CVImageBufferRef imageBuffer, CMTime pts, CMTime dur) {
    auto* st = static_cast<VtCallbackState*>(refCon);
    if (!st) return;
    if (status != noErr) {
        st->lastErr = status;
        return;
    }
    if (!imageBuffer) return;
    const int64_t ptsUs = CMTIME_IS_VALID(pts) ? static_cast<int64_t>(pts.value) * 1'000'000 / std::max<int32_t>(1, pts.timescale) : 0;
    const int64_t durUs = (CMTIME_IS_VALID(dur) && dur.value > 0)
        ? static_cast<int64_t>(dur.value) * 1'000'000 / std::max<int32_t>(1, dur.timescale)
        : st->pendingDurUs;

    CVPixelBufferRetain(imageBuffer);
    ReorderFrame rf{ptsUs, std::max<int64_t>(1, durUs), imageBuffer};
    auto it = std::lower_bound(st->frames.begin(), st->frames.end(), ptsUs,
                               [](const ReorderFrame& a, int64_t p) { return a.ptsUs < p; });
    st->frames.insert(it, rf);
}

CMVideoFormatDescriptionRef buildFormatDesc(CMVideoCodecType codec, int width, int height,
                                            const std::string& atomName, const std::vector<uint8_t>& atomData,
                                            bool bt709, bool fullRange) {
    CFMutableDictionaryRef ext = CFDictionaryCreateMutable(kCFAllocatorDefault, 6,
                                                           &kCFTypeDictionaryKeyCallBacks,
                                                           &kCFTypeDictionaryValueCallBacks);
    if (!ext) return nullptr;
    if (!atomName.empty() && !atomData.empty()) {
        CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, atomName.c_str(), kCFStringEncodingASCII);
        CFDataRef data = CFDataCreate(kCFAllocatorDefault, atomData.data(), static_cast<CFIndex>(atomData.size()));
        CFMutableDictionaryRef atoms = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
                                                                 &kCFTypeDictionaryKeyCallBacks,
                                                                 &kCFTypeDictionaryValueCallBacks);
        if (key && data && atoms) {
            CFDictionarySetValue(atoms, key, data);
            CFDictionarySetValue(ext, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
        }
        if (key) CFRelease(key);
        if (data) CFRelease(data);
        if (atoms) CFRelease(atoms);
    }
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_YCbCrMatrix,
                         bt709 ? kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2
                               : kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4);
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_ColorPrimaries,
                         bt709 ? kCMFormatDescriptionColorPrimaries_ITU_R_709_2
                               : kCMFormatDescriptionColorPrimaries_SMPTE_C);
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_TransferFunction,
                         kCMFormatDescriptionTransferFunction_ITU_R_709_2);
    CFDictionarySetValue(ext, kCMFormatDescriptionExtension_FullRangeVideo,
                         fullRange ? kCFBooleanTrue : kCFBooleanFalse);

    CMVideoFormatDescriptionRef desc = nullptr;
    OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, width, height, ext, &desc);
    CFRelease(ext);
    return (st == noErr) ? desc : nullptr;
}

}   // namespace

struct VideoDecoder::Ff {
    StreamSource src;

    // Container mode
    bool isWebm = false;
    Mp4TrackInfo mp4;
    std::unique_ptr<BufferByteReader> mkvReader;
    std::unique_ptr<MkvVideoDemuxer> mkv;

    // Fragmented MP4 iteration
    std::vector<Mp4Fragment> frags;
    bool scannedAllFrags = false;
    int64_t nextScanOffset = 0;
    size_t fragIdx = 0;
    std::vector<Mp4Sample> curSamples;
    size_t sampleIdx = 0;
    bool usingIndexOffset = false;

    // VideoToolbox
    CMVideoFormatDescriptionRef fmtDesc = nullptr;
    VTDecompressionSessionRef session = nullptr;
    VTPixelTransferSessionRef transfer = nullptr;
    VtCallbackState cb;
    CVPixelBufferRef readyPb = nullptr;
    int64_t editUs = 0;
    bool draining = false;
    bool positioned = true;
    int badPackets = 0;

    ~Ff() {
        clearReorder();
        if (session) {
            VTDecompressionSessionWaitForAsynchronousFrames(session);
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
        }
        if (transfer) {
            VTPixelTransferSessionInvalidate(transfer);
            CFRelease(transfer);
        }
        if (fmtDesc) CFRelease(fmtDesc);
    }

    void clearReorder() {
        if (readyPb) {
            CVPixelBufferRelease(readyPb);
            readyPb = nullptr;
        }
        cb.clear();
    }

    bool createSession(std::string& errOut) {
        VTRegisterSupplementalVideoDecoderIfAvailable(isWebm ? mkv->track().codecType : mp4.codecType);
        CFMutableDictionaryRef dstAttrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 2,
                                                                    &kCFTypeDictionaryKeyCallBacks,
                                                                    &kCFTypeDictionaryValueCallBacks);
        SInt32 bgra = kCVPixelFormatType_32BGRA;
        CFNumberRef fmtNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bgra);
        CFMutableDictionaryRef ioProps = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                                   &kCFTypeDictionaryKeyCallBacks,
                                                                   &kCFTypeDictionaryValueCallBacks);
        if (dstAttrs && fmtNum) CFDictionarySetValue(dstAttrs, kCVPixelBufferPixelFormatTypeKey, fmtNum);
        if (dstAttrs && ioProps) CFDictionarySetValue(dstAttrs, kCVPixelBufferIOSurfacePropertiesKey, ioProps);
        if (fmtNum) CFRelease(fmtNum);
        if (ioProps) CFRelease(ioProps);

        CFMutableDictionaryRef decSpec = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
                                                                   &kCFTypeDictionaryKeyCallBacks,
                                                                   &kCFTypeDictionaryValueCallBacks);
        if (decSpec) {
            CFDictionarySetValue(decSpec, kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder, kCFBooleanTrue);
        }

        VTDecompressionOutputCallbackRecord rec{vtOutputCallback, &cb};
        OSStatus st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmtDesc, decSpec, dstAttrs, &rec, &session);
        if (st != noErr) {
            if (decSpec) {
                CFRelease(decSpec);
                decSpec = nullptr;
            }
            st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmtDesc, nullptr, dstAttrs, &rec, &session);
        }
        if (decSpec) CFRelease(decSpec);
        if (dstAttrs) CFRelease(dstAttrs);
        if (st != noErr || !session) {
            errOut = std::format("VideoToolbox session failed ({})", static_cast<int>(st));
            return false;
        }
        return true;
    }

    bool ensureFragsUntil(uint64_t targetTicks, size_t targetIndex) {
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
            if (!readBoxHeader(src, nextScanOffset, totalLen, bh)) {
                if (src.ioFailed || src.ioCancelled) return false;
                scannedAllFrags = true;
                break;
            }
            if (!boxIs(reinterpret_cast<const uint8_t*>(bh.type), "moof")) {
                nextScanOffset += bh.size;
                continue;
            }
            std::vector<uint8_t> mbuf;
            if (!src.readAll(nextScanOffset, static_cast<size_t>(bh.size), mbuf)) return false;
            std::vector<Mp4Sample> tmp;
            uint64_t startTicks = 0;
            if (parseMoof(mp4, mbuf.data(), mbuf.size(), nextScanOffset, tmp, startTicks)) {
                int64_t endOff = nextScanOffset + bh.size;
                BoxHeader mdatBh{};
                if (endOff + 8 <= totalLen && readBoxHeader(src, endOff, totalLen, mdatBh) &&
                    boxIs(reinterpret_cast<const uint8_t*>(mdatBh.type), "mdat")) {
                    endOff += mdatBh.size;
                } else if (src.ioFailed || src.ioCancelled) {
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

    bool loadFragmentAtOffset(int64_t off) {
        const int64_t totalLen = src.length();
        while (off + 8 <= totalLen) {
            BoxHeader bh{};
            if (!readBoxHeader(src, off, totalLen, bh)) return false;
            if (boxIs(reinterpret_cast<const uint8_t*>(bh.type), "moof")) {
                std::vector<uint8_t> mbuf;
                if (!src.readAll(off, static_cast<size_t>(bh.size), mbuf)) return false;
                uint64_t dummy = 0;
                parseMoof(mp4, mbuf.data(), mbuf.size(), off, curSamples, dummy);
                int64_t endOff = off + bh.size;
                BoxHeader mdatBh{};
                if (endOff + 8 <= totalLen && readBoxHeader(src, endOff, totalLen, mdatBh) &&
                    boxIs(reinterpret_cast<const uint8_t*>(mdatBh.type), "mdat")) {
                    endOff += mdatBh.size;
                }
                nextScanOffset = endOff;
                sampleIdx = 0;
                return !curSamples.empty();
            }
            off += bh.size;
        }
        curSamples.clear();
        sampleIdx = 0;
        return false;
    }

    bool loadFragment(size_t idx) {
        if (!ensureFragsUntil(UINT64_MAX, idx)) return false;
        if (idx >= frags.size()) {
            curSamples.clear();
            sampleIdx = 0;
            return false;
        }
        const int64_t off = frags[idx].moofOffset;
        BoxHeader bh{};
        if (!readBoxHeader(src, off, src.length(), bh)) return false;
        std::vector<uint8_t> mbuf;
        if (!src.readAll(off, static_cast<size_t>(bh.size), mbuf)) return false;
        uint64_t dummy = 0;
        parseMoof(mp4, mbuf.data(), mbuf.size(), off, curSamples, dummy);
        fragIdx = idx;
        sampleIdx = 0;
        return true;
    }

    bool decodePacket(const uint8_t* bytes, size_t size, int64_t ptsUs, int64_t dtsUs, int64_t durUs) {
        CMBlockBufferRef block = nullptr;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault,
                                                         const_cast<uint8_t*>(bytes),
                                                         size,
                                                         kCFAllocatorNull,
                                                         nullptr, 0, size, 0, &block);
        if (st != noErr || !block) return false;

        CMSampleTimingInfo timing{};
        timing.duration = CMTimeMake(std::max<int64_t>(1, durUs), 1'000'000);
        timing.presentationTimeStamp = CMTimeMake(ptsUs, 1'000'000);
        timing.decodeTimeStamp = CMTimeMake(dtsUs, 1'000'000);
        const size_t sz = size;

        CMSampleBufferRef sample = nullptr;
        st = CMSampleBufferCreateReady(kCFAllocatorDefault, block, fmtDesc, 1, 1, &timing, 1, &sz, &sample);
        CFRelease(block);
        if (st != noErr || !sample) return false;

        cb.pendingDurUs = std::max<int64_t>(1, durUs);
        cb.lastErr = noErr;
        VTDecodeInfoFlags outFlags = 0;
        st = VTDecompressionSessionDecodeFrame(session, sample, 0, nullptr, &outFlags);
        CFRelease(sample);
        return st == noErr && cb.lastErr == noErr;
    }
};

VideoDecoder::VideoDecoder(Source source, int64_t startUs) : source_(std::move(source)) { start(startUs); }

VideoDecoder::~VideoDecoder() { stop(); }

void VideoDecoder::run() {
    audio::plat::setThreadName("st-video-decode");
    if (open()) {
        state_.store(DecoderState::Running, std::memory_order_release);
        while (decodeOne()) {
        }
    }
    ff_.reset();
    if (buffer_) {
        buffer_->cancel();
        buffer_->release();
    }
}

bool VideoDecoder::open() {
    {
        std::lock_guard lock(mutex_);
        if (quit_) return false;
        buffer_ = std::make_shared<audio::ProgressiveBuffer>(source_.url, source_.localPath, source_.contentLength, nullptr);
        buffer_->setReadAhead(source_.readAheadBytes);
        buffer_->start();
    }
    const int64_t length = buffer_->waitForLength();
    if (length < 0) {
        fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
        return false;
    }

    ff_ = std::make_unique<Ff>();
    Ff& f = *ff_;
    f.src.buffer = buffer_;

    VideoFormat vf;
    std::string codecName;
    if (source_.mimeType == "video/webm") {
        f.isWebm = true;
        f.mkvReader = std::make_unique<BufferByteReader>(&f.src);
        f.mkv = std::make_unique<MkvVideoDemuxer>();
        if (!f.mkv->open(*f.mkvReader)) {
            fail(f.src.ioFailed && !buffer_->errorMessage().empty() ? buffer_->errorMessage()
                                                                   : std::string("invalid WebM video stream"));
            return false;
        }
        const auto& tr = f.mkv->track();
        vf.width = vf.texWidth = tr.width;
        vf.height = vf.texHeight = tr.height;
        vf.fps = tr.defaultDurNs > 0 ? 1e9 / tr.defaultDurNs : 30.0;
        vf.bt709 = tr.bt709;
        vf.fullRange = tr.fullRange;
        vf.hardware = false;
        codecName = tr.codecName;
        if (!tr.vpcC.empty()) f.fmtDesc = buildFormatDesc(tr.codecType, tr.width, tr.height, "vpcC", tr.vpcC, tr.bt709, tr.fullRange);
        else if (!tr.av1C.empty()) f.fmtDesc = buildFormatDesc(tr.codecType, tr.width, tr.height, "av1C", tr.av1C, tr.bt709, tr.fullRange);
        else if (!tr.avcC.empty()) f.fmtDesc = buildFormatDesc(tr.codecType, tr.width, tr.height, "avcC", tr.avcC, tr.bt709, tr.fullRange);
    } else {
        std::vector<uint8_t> head(static_cast<size_t>(std::min<int64_t>(length, 64 * 1024)));
        if (!head.empty() && f.src.readAll(0, head.size(), head)) {
            index_ = parseFmp4Index(head, length);
            if (index_.valid()) {
                ST_LOG_INFO("video", "fragmented MP4: {} segments of ~{:.1f} s, edit {} ms", index_.segments.size(),
                            index_.segments[0].durationUs / 1e6, index_.editUs / 1000);
            }
        }
        int64_t pos = 0;
        bool sawMoov = false;
        int64_t firstFrag = 0;
        std::vector<uint8_t> moovBuf;
        while (pos + 8 <= length) {
            BoxHeader bh{};
            if (!readBoxHeader(f.src, pos, length, bh)) {
                if (f.src.ioFailed) {
                    fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
                    return false;
                }
                break;
            }
            if (boxIs(reinterpret_cast<const uint8_t*>(bh.type), "moof") ||
                boxIs(reinterpret_cast<const uint8_t*>(bh.type), "mdat")) {
                if (sawMoov) break;
                pos += bh.size;
                continue;
            }
            if (boxIs(reinterpret_cast<const uint8_t*>(bh.type), "moov")) {
                if (bh.size > (32ll << 20)) {
                    fail("MP4 moov too large");
                    return false;
                }
                if (!f.src.readAll(pos, static_cast<size_t>(bh.size), moovBuf)) {
                    fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
                    return false;
                }
                sawMoov = true;
                firstFrag = pos + bh.size;
                break;
            }
            firstFrag = pos + bh.size;
            pos += bh.size;
        }
        if (!sawMoov || !parseMp4Moov(moovBuf, firstFrag, f.mp4)) {
            fail("no video stream in MP4");
            return false;
        }
        f.editUs = index_.valid() ? index_.editUs : f.mp4.editUs;
        f.nextScanOffset = f.mp4.firstFragOffset;
        f.usingIndexOffset = index_.valid();
        vf.width = vf.texWidth = f.mp4.width;
        vf.height = vf.texHeight = f.mp4.height;
        vf.fps = f.mp4.fps > 0 ? f.mp4.fps : 30.0;
        vf.bt709 = f.mp4.bt709;
        vf.fullRange = f.mp4.fullRange;
        vf.hardware = false;
        codecName = f.mp4.codecName;
        f.fmtDesc = buildFormatDesc(f.mp4.codecType, f.mp4.width, f.mp4.height,
                                    f.mp4.atomName, f.mp4.atomData, f.mp4.bt709, f.mp4.fullRange);
    }

    if (!f.fmtDesc) {
        fail("unsupported video format description");
        return false;
    }
    std::string sessionErr;
    if (!f.createSession(sessionErr)) {
        fail(std::move(sessionErr));
        return false;
    }

    {
        std::lock_guard lock(mutex_);
        format_ = vf;
    }
    ST_LOG_INFO("video", "decoding {}x{} at {:.2f} fps, VideoToolbox ({}), {}{}{}", vf.width, vf.height, vf.fps,
                codecName, vf.bt709 ? "BT.709" : "BT.601", vf.fullRange ? " full range" : "",
                f.editUs ? std::format(", edit {:.1f} ms", f.editUs / 1000.0) : std::string());
    lastPtsUs_ = 0;
    f.positioned = true;
    return true;
}

bool VideoDecoder::seekTo(int64_t us) {
    Ff& f = *ff_;
    f.clearReorder();
    f.draining = false;
    f.positioned = false;
    f.badPackets = 0;
    if (f.session) {
        VTDecompressionSessionWaitForAsynchronousFrames(f.session);
    }

    const int64_t targetUs = std::max<int64_t>(0, us);
    if (f.isWebm) {
        f.mkv->seek(targetUs);
        return true;
    }

    if (f.mp4.fragmented) {
        f.curSamples.clear();
        f.sampleIdx = 0;
        if (index_.valid()) {
            f.usingIndexOffset = true;
            const auto& seg = index_.segments[index_.segmentAt(targetUs)];
            f.nextScanOffset = seg.offset;
            return true;
        }
        const uint64_t targetTicks = static_cast<uint64_t>((targetUs + f.editUs) * static_cast<int64_t>(f.mp4.timescale) / 1'000'000);
        if (!f.ensureFragsUntil(targetTicks, SIZE_MAX)) {
            if (f.src.ioFailed) fail(buffer_->errorMessage());
            return false;
        }
        size_t chosen = 0;
        for (size_t i = 0; i < f.frags.size(); ++i) {
            if (f.frags[i].startTicks <= targetTicks) chosen = i;
            else break;
        }
        if (!f.frags.empty()) f.loadFragment(chosen);
        return true;
    }

    // Unfragmented MP4: binary search preceding keyframe
    const int64_t targetTicks = (targetUs + f.editUs) * static_cast<int64_t>(f.mp4.timescale) / 1'000'000;
    size_t idx = 0;
    for (size_t i = 0; i < f.mp4.staticSamples.size(); ++i) {
        if (f.mp4.staticSamples[i].ptsTicks <= targetTicks && f.mp4.staticSamples[i].isSync) {
            idx = i;
        } else if (f.mp4.staticSamples[i].ptsTicks > targetTicks) {
            break;
        }
    }
    f.sampleIdx = idx;
    return true;
}

bool VideoDecoder::decodeOne() {
    int64_t seekTarget = -1;
    uint32_t gen = 0;
    {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] {
            return quit_ || seekTo_ >= 0 || (!free_.empty() && state_.load() != DecoderState::Ended);
        });
        if (quit_) return false;
        if (seekTo_ >= 0) {
            seekTarget = seekTo_;
            seekTo_ = -1;
            flushQueueLocked();
            discardUntilUs_ = seekTarget;
            seekTarget_ = seekTarget;
            seekStartedAt_ = seekRequestedAt_ ? seekRequestedAt_ : audio::plat::tickMs();
        }
        gen = seekGen_;
    }

    Ff& f = *ff_;
    if (seekTarget >= 0) {
        const bool ahead = f.positioned && !f.draining && state_.load() != DecoderState::Ended && seekTarget >= lastPtsUs_ &&
                           (seekTarget - lastPtsUs_ < 2'000'000 ||
                            (index_.valid() && index_.segmentAt(seekTarget) == index_.segmentAt(lastPtsUs_)));
        if (!ahead && !seekTo(seekTarget)) return false;
        state_.store(DecoderState::Running, std::memory_order_release);
    }

    // 1. Emit the earliest reordered frame when reorder depth is reached or draining.
    if (f.cb.frames.size() >= kMaxReorderDepth || (f.draining && !f.cb.frames.empty())) {
        const ReorderFrame rf = f.cb.frames.front();
        f.cb.frames.erase(f.cb.frames.begin());
        f.readyPb = rf.pb;
        lastPtsUs_ = rf.ptsUs;
        f.positioned = true;
        const bool ok = deliver(rf.ptsUs, rf.durUs, gen);
        if (f.readyPb) {
            CVPixelBufferRelease(f.readyPb);
            f.readyPb = nullptr;
        }
        return ok;
    }

    if (f.draining) {
        state_.store(DecoderState::Ended, std::memory_order_release);
        ST_LOG_DEBUG("video", "end of the video stream");
        return true;
    }

    // 2. Feed next compressed packet to VideoToolbox
    if (f.isWebm) {
        MkvVideoDemuxer::Frame pkt;
        const int r = f.mkv->next(pkt);
        {
            std::lock_guard lock(mutex_);
            if (quit_) return false;
        }
        if (r < 0) {
            if (f.src.ioFailed || buffer_->failed()) {
                fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
                return false;
            }
            return true;
        }
        if (r == 0) {
            VTDecompressionSessionFinishDelayedFrames(f.session);
            VTDecompressionSessionWaitForAsynchronousFrames(f.session);
            f.draining = true;
            return true;
        }
        if (!f.decodePacket(pkt.data.data(), pkt.data.size(), pkt.ptsUs, pkt.ptsUs, pkt.durUs)) {
            if (++f.badPackets > kMaxBadPackets) {
                fail("VideoToolbox decoding failed");
                return false;
            }
        } else {
            f.badPackets = 0;
        }
        return true;
    }

    // MP4 path (fragmented or static)
    const Mp4Sample* smp = nullptr;
    if (f.mp4.fragmented) {
        while (f.sampleIdx >= f.curSamples.size()) {
            if (f.usingIndexOffset) {
                if (!f.loadFragmentAtOffset(f.nextScanOffset)) {
                    if (f.src.ioCancelled || quit_) return false;
                    if (f.src.ioFailed || buffer_->failed()) {
                        fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
                        return false;
                    }
                    VTDecompressionSessionFinishDelayedFrames(f.session);
                    VTDecompressionSessionWaitForAsynchronousFrames(f.session);
                    f.draining = true;
                    return true;
                }
            } else {
                const size_t nextFrag = f.frags.empty() ? 0 : f.fragIdx + 1;
                if (!f.loadFragment(nextFrag)) {
                    if (f.src.ioCancelled || quit_) return false;
                    if (f.src.ioFailed || buffer_->failed()) {
                        fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
                        return false;
                    }
                    VTDecompressionSessionFinishDelayedFrames(f.session);
                    VTDecompressionSessionWaitForAsynchronousFrames(f.session);
                    f.draining = true;
                    return true;
                }
            }
        }
        smp = &f.curSamples[f.sampleIdx++];
    } else {
        if (f.sampleIdx >= f.mp4.staticSamples.size()) {
            VTDecompressionSessionFinishDelayedFrames(f.session);
            VTDecompressionSessionWaitForAsynchronousFrames(f.session);
            f.draining = true;
            return true;
        }
        smp = &f.mp4.staticSamples[f.sampleIdx++];
    }

    std::vector<uint8_t> pktBytes;
    if (!f.src.readAll(smp->offset, smp->size, pktBytes)) {
        std::lock_guard lock(mutex_);
        if (quit_ || f.src.ioCancelled) return false;
        fail(buffer_->errorMessage().empty() ? std::string("download failed") : buffer_->errorMessage());
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        if (quit_) return false;
    }

    const int64_t ptsUs = smp->ptsTicks * 1'000'000 / static_cast<int64_t>(f.mp4.timescale) - f.editUs;
    const int64_t dtsUs = smp->dtsTicks * 1'000'000 / static_cast<int64_t>(f.mp4.timescale) - f.editUs;
    const int64_t durUs = smp->durTicks > 0
        ? static_cast<int64_t>(smp->durTicks) * 1'000'000 / static_cast<int64_t>(f.mp4.timescale)
        : (format().fps > 0 ? static_cast<int64_t>(1e6 / format().fps) : 33'333);

    if (!f.decodePacket(pktBytes.data(), pktBytes.size(), ptsUs, dtsUs, durUs)) {
        if (++f.badPackets > kMaxBadPackets) {
            fail("VideoToolbox decoding failed");
            return false;
        }
    } else {
        f.badPackets = 0;
    }
    return true;
}

bool VideoDecoder::deliver(int64_t ptsUs, int64_t durUs, uint32_t gen) {
    Ff& f = *ff_;
    CVPixelBufferRef pb = f.readyPb;
    if (!pb) return true;

    int slot = -1;
    {
        std::lock_guard lock(mutex_);
        if (gen != seekGen_ || seekTo_ >= 0 || ptsUs + durUs <= discardUntilUs_ || free_.empty()) return true;
        slot = free_.back();
        free_.pop_back();
    }

    auto giveBack = [&] {
        std::lock_guard lock(mutex_);
        free_.push_back(slot);
    };

    CVPixelBufferRef bgraPb = pb;
    bool retainedTemp = false;
    if (CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_32BGRA) {
        if (!f.transfer) VTPixelTransferSessionCreate(kCFAllocatorDefault, &f.transfer);
        const size_t pw = CVPixelBufferGetWidth(pb);
        const size_t ph = CVPixelBufferGetHeight(pb);
        CVPixelBufferRef dstPb = nullptr;
        if (f.transfer &&
            CVPixelBufferCreate(kCFAllocatorDefault, pw, ph, kCVPixelFormatType_32BGRA, nullptr, &dstPb) == kCVReturnSuccess &&
            VTPixelTransferSessionTransferImage(f.transfer, pb, dstPb) == noErr) {
            bgraPb = dstPb;
            retainedTemp = true;
        } else {
            if (dstPb) CVPixelBufferRelease(dstPb);
            giveBack();
            return true;
        }
    }

    const int w = static_cast<int>(CVPixelBufferGetWidth(bgraPb));
    const int h = static_cast<int>(CVPixelBufferGetHeight(bgraPb));
    if (w <= 0 || h <= 0) {
        if (retainedTemp) CVPixelBufferRelease(bgraPb);
        giveBack();
        return true;
    }

    VideoFormat vf = format();
    if (vf.width != w || vf.height != h || vf.texWidth != w || vf.texHeight != h) {
        vf.width = vf.texWidth = w;
        vf.height = vf.texHeight = h;
        {
            std::lock_guard lock(mutex_);
            format_ = vf;
        }
        ST_LOG_INFO("video", "frames of {}x{}", w, h);
    }

    Slot& s = slots_[slot];
    const size_t row = static_cast<size_t>(w) * 4;
    if (s.pixels.size() != row * static_cast<size_t>(h)) {
        if (!s.pixels.empty()) slotGen_.fetch_add(1, std::memory_order_acq_rel);
        slotBytes_ += row * static_cast<size_t>(h) - s.pixels.size();
        s.pixels.assign(row * static_cast<size_t>(h), 0);
    }

    bool ok = false;
    if (CVPixelBufferLockBaseAddress(bgraPb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        const uint8_t* srcBase = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(bgraPb));
        const size_t srcStride = CVPixelBufferGetBytesPerRow(bgraPb);
        if (srcBase && srcStride >= row) {
            for (int y = 0; y < h; ++y) {
                std::memcpy(s.pixels.data() + static_cast<size_t>(y) * row,
                            srcBase + static_cast<size_t>(y) * srcStride, row);
            }
            ok = true;
        }
        CVPixelBufferUnlockBaseAddress(bgraPb, kCVPixelBufferLock_ReadOnly);
    }
    if (retainedTemp) CVPixelBufferRelease(bgraPb);

    std::lock_guard lock(mutex_);
    if (!ok || gen != seekGen_ || seekTo_ >= 0) {
        free_.push_back(slot);
        return true;
    }
    ready_.push_back({ptsUs, durUs, slot});
    if (seekStartedAt_ > 0) {
        const uint64_t took = audio::plat::tickMs() - seekStartedAt_;
        seekLatencyMs_.store(static_cast<double>(took), std::memory_order_relaxed);
        ST_LOG_DEBUG("video", "first frame {:.3f} s after the seek to {:.3f} s, {} ms",
                     ptsUs / 1e6, seekTarget_ / 1e6, took);
        seekStartedAt_ = 0;
    }
    return true;
}

}   // namespace st::video
