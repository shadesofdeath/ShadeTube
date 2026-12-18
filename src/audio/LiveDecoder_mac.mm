// LiveDecoder on macOS: AudioToolbox AudioConverter for MPEG audio (layer I / II / III) and ADTS AAC (incl. HE-AAC),
// built-in XiphCodecs for Opus and Vorbis (see LiveDecoder.h).
#include "audio/LiveDecoder.h"

#include "core/Log.h"

#import <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace st::audio {

namespace {

struct PacketInput {
    const uint8_t* data = nullptr;
    UInt32 size = 0;
    AudioStreamPacketDescription aspd{};
    bool consumed = false;
};

OSStatus packetInputProc(AudioConverterRef, UInt32* ioNumberDataPackets, AudioBufferList* ioData,
                         AudioStreamPacketDescription** outDataPacketDescription, void* inUserData) {
    auto* in = static_cast<PacketInput*>(inUserData);
    if (in->consumed || !in->data || in->size == 0) {
        *ioNumberDataPackets = 0;
        ioData->mBuffers[0].mData = nullptr;
        ioData->mBuffers[0].mDataByteSize = 0;
        return noErr;
    }
    in->consumed = true;
    *ioNumberDataPackets = 1;
    ioData->mNumberBuffers = 1;
    ioData->mBuffers[0].mNumberChannels = 0;
    ioData->mBuffers[0].mData = const_cast<uint8_t*>(in->data);
    ioData->mBuffers[0].mDataByteSize = in->size;
    if (outDataPacketDescription) {
        in->aspd.mStartOffset = 0;
        in->aspd.mVariableFramesInPacket = 0;
        in->aspd.mDataByteSize = in->size;
        *outDataPacketDescription = &in->aspd;
    }
    return noErr;
}

AudioFormatID codecFormatId(const live::Frame& f) {
    if (f.codec == live::Codec::Mpeg) {
        switch (f.layer) {
        case 3: return kAudioFormatMPEGLayer3;
        case 2: return kAudioFormatMPEGLayer2;
        case 1: return kAudioFormatMPEGLayer1;
        default: return 0;
        }
    }
    if (f.codec == live::Codec::Aac) {
        if (f.objectType == 29) return kAudioFormatMPEG4AAC_HE_V2;
        if (f.objectType == 5) return kAudioFormatMPEG4AAC_HE;
        return kAudioFormatMPEG4AAC;
    }
    return 0;
}

}   // namespace

struct LiveDecoder::Ff {
    AudioConverterRef converter = nullptr;
    AudioStreamBasicDescription src{};
    AudioStreamBasicDescription dst{};
    live::Codec codec = live::Codec::None;
    UInt32 outChannels = 0;
    UInt32 outRate = 0;
    std::vector<float> buf;

    ~Ff() {
        if (converter) AudioConverterDispose(converter);
    }

    bool init(const AudioStreamBasicDescription& inDesc, AudioStreamBasicDescription outDesc) {
        if (converter) {
            AudioConverterDispose(converter);
            converter = nullptr;
        }
        src = inDesc;
        dst = outDesc;
        OSStatus err = AudioConverterNew(&src, &dst, &converter);
        if (err != noErr && src.mFormatID != kAudioFormatMPEG4AAC && codec == live::Codec::Aac) {
            src.mFormatID = kAudioFormatMPEG4AAC;
            err = AudioConverterNew(&src, &dst, &converter);
        }
        if (err != noErr || !converter) return false;
        outRate = static_cast<UInt32>(dst.mSampleRate);
        outChannels = dst.mChannelsPerFrame;
        return true;
    }
};

LiveDecoder::LiveDecoder() = default;
LiveDecoder::~LiveDecoder() { close(); }

void LiveDecoder::close() {
    ff_.reset();
    opus_.reset();
    vorbis_.reset();
    key_ = 0;
    rate_ = channels_ = sourceChannels_ = skip_ = 0;
}

HRESULT LiveDecoder::open(const live::Frame& f, bool& unsupported) {
    close();
    unsupported = false;
    if (f.codec == live::Codec::Opus) {
        auto dec = std::make_unique<xiph::OpusPacketDecoder>();
        if (!dec->open(f.codecPrivate.data(), f.codecPrivate.size())) {
            unsupported = true;
            return MF_E_INVALIDMEDIATYPE;
        }
        rate_ = 48000;
        sourceChannels_ = dec->channels();
        skip_ = dec->head().preSkip;
        opus_ = std::move(dec);
    } else if (f.codec == live::Codec::Vorbis) {
        auto dec = std::make_unique<xiph::VorbisPacketDecoder>();
        if (!f.vorbis || !dec->open(f.vorbis->packets)) {
            unsupported = true;
            return MF_E_INVALIDMEDIATYPE;
        }
        rate_ = dec->sampleRate();
        sourceChannels_ = dec->channels();
        vorbis_ = std::move(dec);
    }
    if (opus_ || vorbis_) {
        channels_ = std::min<uint32_t>(sourceChannels_, 2);
        key_ = live::frameConfigKey(f);
        return S_OK;
    }

    const AudioFormatID fmtId = codecFormatId(f);
    if (fmtId == 0 || !f.sampleRate || !f.channels) {
        unsupported = true;
        return MF_E_INVALIDMEDIATYPE;
    }

    AudioStreamBasicDescription inDesc{};
    inDesc.mSampleRate = static_cast<Float64>(f.sampleRate);
    inDesc.mFormatID = fmtId;
    inDesc.mChannelsPerFrame = static_cast<UInt32>(f.channels);
    inDesc.mFramesPerPacket = static_cast<UInt32>(f.samples ? f.samples : (f.codec == live::Codec::Aac ? 1024 : 1152));

    const UInt32 outCh = std::min<UInt32>(inDesc.mChannelsPerFrame, 2u);
    AudioStreamBasicDescription outDesc{};
    outDesc.mSampleRate = inDesc.mSampleRate;
    outDesc.mFormatID = kAudioFormatLinearPCM;
    outDesc.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    outDesc.mBitsPerChannel = 32;
    outDesc.mChannelsPerFrame = outCh;
    outDesc.mFramesPerPacket = 1;
    outDesc.mBytesPerFrame = outCh * sizeof(float);
    outDesc.mBytesPerPacket = outDesc.mBytesPerFrame;

    auto ff = std::make_unique<Ff>();
    ff->codec = f.codec;
    if (!ff->init(inDesc, outDesc)) {
        unsupported = true;
        return MF_E_TOPO_CODEC_NOT_FOUND;
    }
    ff_ = std::move(ff);
    rate_ = ff_->outRate;
    channels_ = ff_->outChannels;
    key_ = live::frameConfigKey(f);
    return S_OK;
}

void LiveDecoder::flush() {
    if (ff_ && ff_->converter) AudioConverterReset(ff_->converter);
    if (opus_) {
        opus_->reset();
        skip_ = opus_->head().preSkip;
    }
    if (vorbis_) vorbis_->reset();
}

HRESULT LiveDecoder::decode(const live::Frame& f, std::vector<float>& out) {
    if (opus_ || vorbis_) return decodeXiph(f, out);
    if (!ff_ || !ff_->converter) return MF_E_NOT_INITIALIZED;

    const uint8_t* pktPtr = f.data.data();
    size_t pktSize = f.data.size();
    if (f.codec == live::Codec::Aac) {
        if (const auto hdr = live::parseAdtsHeader(pktPtr, pktSize)) {
            if (hdr->headerLength <= pktSize) {
                pktPtr += hdr->headerLength;
                pktSize -= hdr->headerLength;
            }
        }
    }
    if (pktSize == 0) return S_OK;

    Ff& d = *ff_;
    PacketInput input{pktPtr, static_cast<UInt32>(pktSize), {}, false};
    const UInt32 wantFrames = std::max<UInt32>(2048, static_cast<UInt32>(f.samples * 2));
    d.buf.resize(static_cast<size_t>(wantFrames) * d.outChannels);

    AudioBufferList abl{};
    abl.mNumberBuffers = 1;
    abl.mBuffers[0].mNumberChannels = d.outChannels;
    abl.mBuffers[0].mDataByteSize = static_cast<UInt32>(d.buf.size() * sizeof(float));
    abl.mBuffers[0].mData = d.buf.data();

    UInt32 ioPackets = wantFrames;
    const OSStatus err = AudioConverterFillComplexBuffer(d.converter, packetInputProc, &input, &ioPackets, &abl, nullptr);
    if (err != noErr && ioPackets == 0) return E_FAIL;
    if (ioPackets > 0) {
        out.insert(out.end(), d.buf.data(), d.buf.data() + static_cast<size_t>(ioPackets) * d.outChannels);
    }
    return S_OK;
}

}   // namespace st::audio
