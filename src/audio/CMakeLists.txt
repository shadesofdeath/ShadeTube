# st_audio: playback engine (AudioEngine) + queue logic (Player, added later).
# Internal pieces (ProgressiveBuffer, MfByteStream, Decoder, Track, WasapiOutput, Spectrum) are
# implementation details of AudioEngine; only AudioEngine.h (and later Player.h) are public.
# Platform split: Foo.cpp is shared, Foo_win.cpp / Foo_linux.cpp hold what differs (audio/Platform.h: events, clock,
# thread names). Windows: Media Foundation, WASAPI, WinHTTP. Linux: FFmpeg, miniaudio, libcurl (docs/DEVELOPMENT.md 3.85).
add_library(st_audio STATIC
    AudioEngine.cpp AudioEngine.h
    Platform.h FileIo.h                         # events / clock / thread names; stdio with 64-bit offsets
    ProgressiveBuffer.cpp ProgressiveBuffer.h   # range-request download into one contiguous buffer
    ByteStreamView.h                            # a few replaced bytes in front of the buffer (fragmented MP4)
    Fmp4Index.cpp Fmp4Index.h                   # fragmented MP4: sidx segment index, edit lists freed (pure)
    Decoder.cpp Decoder.h                       # built-in, MF Source Reader (Windows) or FFmpeg (Linux) -> float PCM
    XiphDecoder.cpp XiphDecoder.h               # built-in: Ogg Opus / Vorbis, WebM / Matroska Opus / Vorbis
    XiphCodecs.cpp XiphCodecs.h                 # libopus / libvorbis packet decoders, downmix, Vorbis comments
    Matroska.cpp Matroska.h                     # minimal WebM / Matroska audio demuxer
    Resampler.cpp Resampler.h                   # windowed-sinc rate conversion (built-in decoders)
    XiphTags.cpp XiphTags.h                     # Ogg Opus / Vorbis file info for the local library (tags, cover)
    Track.cpp Track.h                           # buffer + decode thread + PCM ring
    Spectrum.cpp Spectrum.h                     # Hann + radix-2 FFT -> log bands; the waveform tap (seqlock)
    Fft.cpp Fft.h                               # the 2048-point FFT + Hann window (spectrum, visualizer)
    VisualAnalysis.cpp VisualAnalysis.h         # the visualizer's bands, peaks, energies, beats, waveform (pure)
    Equalizer.cpp Equalizer.h                   # 10-band peaking biquads + presets (also drawn by Ayarlar > SES)
    ParametricEq.cpp ParametricEq.h             # headphone correction: RBJ peaking / shelf biquads, ParametricEQ.txt
    Crossfeed.cpp Crossfeed.h                   # headphone crossfeed: low-passed difference signal (bs2b presets)
    SpeechDsp.cpp SpeechDsp.h                   # podcast speech: silence trimming, voice boost (speech EQ + compressor)
    ReplayGain.cpp ReplayGain.h                 # ReplayGain track gain from ID3 / FLAC / MP4 tags (local files)
    Limiter.cpp Limiter.h                       # look-ahead output limiter (-0.3 dBFS ceiling)
    TimeStretch.cpp TimeStretch.h               # playback speed without a pitch change (WSOLA)
    Downloader.cpp Downloader.h                 # offline download + PCM->MP3 transcode (MF / libmp3lame) + ID3
    Tempo.cpp Tempo.h                           # BPM: onset envelope + autocorrelation comb, file analysis
    AutoMix.cpp AutoMix.h                       # AutoMix: beat grids, mix plan, crossover + transition DSP
    Key.cpp Key.h                               # musical key (chroma + key profiles) and energy of an excerpt
    KeyNotation.cpp KeyNotation.h               # key names, Camelot / Open Key codes, parsing, compatibility (std only)
    LiveStream.cpp LiveStream.h                 # live radio: playlists, ICY / HLS, rolling buffer, reconnects
    LiveParsers.cpp LiveParsers.h               # MPEG / ADTS / Ogg framing, ICY, playlists, HLS, TS, fMP4
    LiveDecoder.cpp LiveDecoder.h               # one compressed frame at a time (MFT / FFmpeg; Opus / Vorbis built in)
    HttpStream.h                                # sequential HTTP reader for live streams
    MediaFeed.cpp MediaFeed.h                   # cast to device: a track's bytes as served (original / WAV / L16)
    TagWriter.cpp TagWriter.h                   # tag editor core: ID3v2 / FLAC / MP4 read + safe rewrite
)
if(WIN32)
    target_sources(st_audio PRIVATE
        ProgressiveBuffer_win.cpp               # WinHTTP, memory-mapped temp file
        MfByteStream.cpp MfByteStream.h         # IMFByteStream over the buffer
        Decoder_win.cpp                         # MF Source Reader
        WasapiOutput.cpp WasapiOutput.h         # WASAPI event-driven render client (shared / exclusive)
        LiveDecoder_win.cpp                     # decoder MFTs
        HttpStream_win.cpp                      # WinHTTP (+ socket for "ICY 200 OK")
    )
    target_link_libraries(st_audio
        PUBLIC st_core
        PRIVATE mfplat mfreadwrite mfuuid ole32 avrt winhttp advapi32 ws2_32 bcrypt
                xiph_opusfile xiph_vorbis xiph_opus xiph_ogg)
else()
    # FFmpeg (system libraries, LGPL, linked dynamically): demuxing + decoding (Decoder, LiveDecoder), resampling to
    # the device rate, MP3 encoding for downloads (libmp3lame inside libavcodec), AES-128 for HLS (libavutil).
    # OpenSSL: SHA-256 of the audio payload (TagWriter). GLib (through st_core): Latin-1 best fit (TagWriter).
    pkg_check_modules(ST_FFMPEG REQUIRED IMPORTED_TARGET GLOBAL libavformat libavcodec libswresample libavutil)
    add_subdirectory(${PROJECT_SOURCE_DIR}/external/miniaudio ${CMAKE_BINARY_DIR}/external/miniaudio EXCLUDE_FROM_ALL)
    target_sources(st_audio PRIVATE
        Platform_linux.cpp                      # eventfd events, CLOCK_MONOTONIC, SIGBUS-guarded copies
        CurlCommon.cpp CurlCommon.h             # libcurl: options, proxy, errors
        ProgressiveBuffer_linux.cpp             # libcurl multi, memory-mapped temp file
        FfmpegIo.cpp FfmpegIo.h                 # AVIOContext over the buffer
        Decoder_linux.cpp                       # FFmpeg: libavformat + libavcodec + libswresample
        MiniaudioOutput.cpp MiniaudioOutput.h   # miniaudio: PulseAudio / ALSA / null
        LiveDecoder_linux.cpp                   # FFmpeg MP3 / MP2 / AAC
        HttpStream_linux.cpp                    # libcurl ("ICY 200 OK" as a status line)
    )
    target_link_libraries(st_audio
        PUBLIC st_core
        PRIVATE miniaudio PkgConfig::ST_FFMPEG CURL::libcurl OpenSSL::Crypto Threads::Threads
                xiph_opusfile xiph_vorbis xiph_opus xiph_ogg)
endif()
