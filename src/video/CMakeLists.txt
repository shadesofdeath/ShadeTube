# st_video: video mode's picture (the music video of the song, silent, slaved to the audio clock). Reuses st_audio's
# ranged download (ProgressiveBuffer) and IMFByteStream (MfByteStream); decodes with Media Foundation on gfx::Device's
# D3D11 device. The stream choice itself lives in st_youtube (VideoStreams).
# Linux: the same download through st_audio's FfmpegIo, FFmpeg's software decoders and libswscale to BGRA in memory;
# the picture is handed to the window side as pixels (VideoPlayer::Picture), no graphics device.
add_library(st_video STATIC
    Available.h                         # kAvailable (video mode offered) / kDecoderAvailable (this module works)
    SyncScheduler.cpp SyncScheduler.h   # A/V scheduler: frame to show for the audio clock, drops, resyncs (pure)
    Fmp4Index.h                         # st_audio's fragmented MP4 index under the video namespace
    VideoDecoder.cpp VideoDecoder.h     # the frame queue, slots, seeks and skips (shared)
    VideoPlayer.h                       # UI side: scheduler + the frame on screen
    Soundtrack.cpp Soundtrack.h         # an audio stream decoded whole to 12 kHz mono (the official video's alignment)
    AudioAlign.cpp AudioAlign.h         # song <-> music video soundtrack alignment, the time map (pure)
)
if(WIN32)
    target_sources(st_video PRIVATE
        VideoDecoder_win.cpp            # download -> MF Source Reader (DXVA) -> NV12 slots, own thread
        VideoPlayer_win.cpp             # GPU NV12 -> BGRA -> ID2D1Bitmap1
    )
    target_link_libraries(st_video
        PUBLIC st_core st_gfx
        PRIVATE st_audio mfplat mfreadwrite mfuuid propsys d3d11 dxgi)
else()
    pkg_check_modules(ST_SWSCALE REQUIRED IMPORTED_TARGET libswscale)
    target_sources(st_video PRIVATE
        VideoDecoder_linux.cpp          # download -> FfmpegIo -> libavformat / libavcodec -> libswscale BGRA slots
        VideoPlayer_linux.cpp           # the picked frame copied into a BGRA picture
    )
    target_link_libraries(st_video
        PUBLIC st_core
        PRIVATE st_audio PkgConfig::ST_FFMPEG PkgConfig::ST_SWSCALE Threads::Threads)
endif()
