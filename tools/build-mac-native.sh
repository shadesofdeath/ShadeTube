#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build-mac"
OBJ="$OUT/obj"
GEN_INC="$OUT/gen-inc"
APP="$OUT/ShadeTube.app"
CONTENTS="$APP/Contents"
MACOS="$CONTENTS/MacOS"
RESOURCES="$CONTENTS/Resources"

mkdir -p "$OBJ" "$GEN_INC/ogg" "$MACOS" "$RESOURCES"

cat > "$GEN_INC/ogg/config_types.h" << 'EOF'
#ifndef __CONFIG_TYPES_H__
#define __CONFIG_TYPES_H__
#include <stdint.h>
typedef int16_t ogg_int16_t;
typedef uint16_t ogg_uint16_t;
typedef int32_t ogg_int32_t;
typedef uint32_t ogg_uint32_t;
typedef int64_t ogg_int64_t;
typedef uint64_t ogg_uint64_t;
#endif
EOF

SDK="$(xcrun --sdk macosx --show-sdk-path)"
CC="$(xcrun --sdk macosx --find clang)"
CXX="$(xcrun --sdk macosx --find clang++)"

SYS_INCS=(
    "-I$GEN_INC"
    "-I$ROOT/external/libogg/include"
    "-I$ROOT/external/libopus/include"
    "-I$ROOT/external/opusfile/include"
    "-isystem" "$ROOT/external/libvorbis/include"
    "-isystem" "$ROOT/external/miniaudio"
    "-I$ROOT/external/quickjs-ng"
    "-I$ROOT/external/qrcodegen"
    "-I$ROOT/external/YoutubeExplode/include"
    "-I$ROOT/external/YoutubeExplode/third_party"
)

C_BASE=(
    -isysroot "$SDK"
    -mmacosx-version-min=26.0
    -std=c11
    -g -O2
    -w
)

CXX_EXT_FLAGS=(
    -isysroot "$SDK"
    -mmacosx-version-min=26.0
    -std=c++20
    -g -O2
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
    -DST_NATIVE_MAC=1
    -DST_MAC=1
    -DYTE_HTTP_APPLE=1
    "-I$ROOT/external/YoutubeExplode/include"
    "-I$ROOT/external/YoutubeExplode/src"
    "-I$ROOT/external/YoutubeExplode/third_party"
    "-I$ROOT/external/qrcodegen"
)

CXX_APP_FLAGS=(
    -isysroot "$SDK"
    -mmacosx-version-min=26.0
    -fobjc-arc
    -std=c++20
    -g -O2
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
    -DST_NATIVE_MAC=1
    -DST_MAC=1
    -DST_APP_VERSION=\"0.18.0\"
    -DST_VERSION_SHORT=\"0.18\"
    -DYTE_HTTP_APPLE=1
    -DMA_ENABLE_ONLY_SPECIFIC_BACKENDS
    -DMA_ENABLE_NULL
    -DMA_ENABLE_COREAUDIO
    -DMA_NO_RUNTIME_LINKING
    -DMA_NO_DECODING
    -DMA_NO_ENCODING
    -DMA_NO_GENERATION
    -DMA_NO_RESOURCE_MANAGER
    -DMA_NO_NODE_GRAPH
    -DMA_NO_ENGINE
    "-I$ROOT/src/compat/mac"
    "-I$ROOT/src"
    "${SYS_INCS[@]}"
    -include "$ROOT/src/compat/mac/MacCompat.h"
)

OBJS=()
PIDS=()
throttle() {
    PIDS+=($1)
    if [[ ${#PIDS[@]} -ge 8 ]]; then
        wait "${PIDS[0]}"
        PIDS=("${PIDS[@]:1}")
    fi
}
wait_all() {
    for pid in "${PIDS[@]+"${PIDS[@]}"}"; do
        wait "$pid"
    done
    PIDS=()
}

compile_c() {
    local rel="$1"
    shift
    local src="$ROOT/$rel"
    local safe="${rel//\//__}"
    local obj="$OBJ/${safe}.o"
    OBJS+=("$obj")
    if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
        "$CC" "${C_BASE[@]}" "$@" -c "$src" -o "$obj" &
        throttle $!
    fi
}

# 1. C third-party libraries
for f in external/libogg/src/framing.c external/libogg/src/bitwise.c; do
    compile_c "$f" "-I$ROOT/external/libogg/include" "-I$GEN_INC"
done

OPUS_SRCS=(
    external/libopus/src/opus.c external/libopus/src/opus_decoder.c external/libopus/src/extensions.c
    external/libopus/src/opus_multistream.c external/libopus/src/opus_multistream_decoder.c
    external/libopus/celt/bands.c external/libopus/celt/celt.c external/libopus/celt/celt_decoder.c
    external/libopus/celt/cwrs.c external/libopus/celt/entcode.c external/libopus/celt/entdec.c
    external/libopus/celt/entenc.c external/libopus/celt/kiss_fft.c external/libopus/celt/laplace.c
    external/libopus/celt/mathops.c external/libopus/celt/mdct.c external/libopus/celt/modes.c
    external/libopus/celt/pitch.c external/libopus/celt/celt_lpc.c external/libopus/celt/quant_bands.c
    external/libopus/celt/rate.c external/libopus/celt/vq.c
    external/libopus/silk/CNG.c external/libopus/silk/code_signs.c external/libopus/silk/init_decoder.c
    external/libopus/silk/decode_core.c external/libopus/silk/decode_frame.c external/libopus/silk/decode_parameters.c
    external/libopus/silk/decode_indices.c external/libopus/silk/decode_pulses.c external/libopus/silk/decoder_set_fs.c
    external/libopus/silk/dec_API.c external/libopus/silk/gain_quant.c external/libopus/silk/NLSF_decode.c
    external/libopus/silk/PLC.c external/libopus/silk/shell_coder.c external/libopus/silk/tables_gain.c
    external/libopus/silk/tables_LTP.c external/libopus/silk/tables_NLSF_CB_NB_MB.c
    external/libopus/silk/tables_NLSF_CB_WB.c external/libopus/silk/tables_other.c
    external/libopus/silk/tables_pitch_lag.c external/libopus/silk/tables_pulses_per_block.c
    external/libopus/silk/NLSF_unpack.c external/libopus/silk/stereo_MS_to_LR.c
    external/libopus/silk/stereo_decode_pred.c external/libopus/silk/bwexpander_32.c
    external/libopus/silk/bwexpander.c external/libopus/silk/decode_pitch.c
    external/libopus/silk/inner_prod_aligned.c external/libopus/silk/lin2log.c
    external/libopus/silk/log2lin.c external/libopus/silk/LPC_analysis_filter.c
    external/libopus/silk/LPC_inv_pred_gain.c external/libopus/silk/table_LSF_cos.c
    external/libopus/silk/NLSF2A.c external/libopus/silk/NLSF_stabilize.c
    external/libopus/silk/pitch_est_tables.c external/libopus/silk/resampler.c
    external/libopus/silk/resampler_down2_3.c external/libopus/silk/resampler_down2.c
    external/libopus/silk/resampler_private_AR2.c external/libopus/silk/resampler_private_down_FIR.c
    external/libopus/silk/resampler_private_IIR_FIR.c external/libopus/silk/resampler_private_up2_HQ.c
    external/libopus/silk/resampler_rom.c external/libopus/silk/sum_sqr_shift.c
    external/libopus/silk/sort.c external/libopus/silk/LPC_fit.c external/libopus/silk/interpolate.c
)
for f in "${OPUS_SRCS[@]}"; do
    compile_c "$f" "-I$ROOT/external/libopus/include" "-I$ROOT/external/libopus/celt" "-I$ROOT/external/libopus/silk" "-I$ROOT/external/libopus/src" \
        -DOPUS_BUILD -DUSE_ALLOCA -DHAVE_LRINT -DHAVE_LRINTF -DENABLE_HARDENING
done

for f in external/opusfile/src/info.c external/opusfile/src/internal.c external/opusfile/src/opusfile.c external/opusfile/src/stream.c; do
    compile_c "$f" "-I$ROOT/external/opusfile/include" "-I$ROOT/external/libogg/include" "-I$GEN_INC" "-I$ROOT/external/libopus/include" \
        -DOP_DISABLE_HTTP -DOP_DISABLE_DOCS -DOP_HAVE_LRINTF
done

VORBIS_SRCS=(
    external/libvorbis/lib/analysis.c external/libvorbis/lib/bitrate.c external/libvorbis/lib/block.c
    external/libvorbis/lib/codebook.c external/libvorbis/lib/envelope.c external/libvorbis/lib/floor0.c
    external/libvorbis/lib/floor1.c external/libvorbis/lib/info.c external/libvorbis/lib/lookup.c
    external/libvorbis/lib/lpc.c external/libvorbis/lib/lsp.c external/libvorbis/lib/mapping0.c
    external/libvorbis/lib/mdct.c external/libvorbis/lib/psy.c external/libvorbis/lib/registry.c
    external/libvorbis/lib/res0.c external/libvorbis/lib/sharedbook.c external/libvorbis/lib/smallft.c
    external/libvorbis/lib/synthesis.c external/libvorbis/lib/vorbisfile.c external/libvorbis/lib/window.c
)
for f in "${VORBIS_SRCS[@]}"; do
    compile_c "$f" "-I$ROOT/external/libvorbis/include" "-I$ROOT/external/libvorbis/lib" "-I$ROOT/external/libogg/include" "-I$GEN_INC"
done

for f in external/quickjs-ng/quickjs.c external/quickjs-ng/libregexp.c external/quickjs-ng/libunicode.c external/quickjs-ng/dtoa.c; do
    compile_c "$f" "-I$ROOT/external/quickjs-ng" -D_GNU_SOURCE
done

compile_c "external/miniaudio/miniaudio.c" "-I$ROOT/external/miniaudio" \
    -DMA_ENABLE_ONLY_SPECIFIC_BACKENDS -DMA_ENABLE_NULL -DMA_ENABLE_COREAUDIO \
    -DMA_NO_RUNTIME_LINKING -DMA_NO_DECODING -DMA_NO_ENCODING -DMA_NO_GENERATION \
    -DMA_NO_RESOURCE_MANAGER -DMA_NO_NODE_GRAPH -DMA_NO_ENGINE

# 2. C++ external libraries (YoutubeExplode, qrcodegen)
EXT_CXX_SRCS=(
    external/qrcodegen/qrcodegen.cpp
    external/YoutubeExplode/src/ClientContext.cpp
    external/YoutubeExplode/src/Common.cpp
    external/YoutubeExplode/src/Ids.cpp
    external/YoutubeExplode/src/YoutubeClient.cpp
    external/YoutubeExplode/src/Bridge/BrowseResponses.cpp
    external/YoutubeExplode/src/Bridge/Common.cpp
    external/YoutubeExplode/src/Bridge/Manifests.cpp
    external/YoutubeExplode/src/Bridge/Pages.cpp
    external/YoutubeExplode/src/Bridge/PlayerResponse.cpp
    external/YoutubeExplode/src/Bridge/PlayerSource.cpp
    external/YoutubeExplode/src/Bridge/Cipher/CipherManifest.cpp
    external/YoutubeExplode/src/Bridge/Cipher/JsScanner.cpp
    external/YoutubeExplode/src/Channels/ChannelClient.cpp
    external/YoutubeExplode/src/Http/HttpClient.cpp
    external/YoutubeExplode/src/Playlists/PlaylistClient.cpp
    external/YoutubeExplode/src/Music/MusicClient.cpp
    external/YoutubeExplode/src/Music/TrackMatcher.cpp
    external/YoutubeExplode/src/Search/SearchClient.cpp
    external/YoutubeExplode/src/Utils/Crypto.cpp
    external/YoutubeExplode/src/Utils/Json.cpp
    external/YoutubeExplode/src/Utils/StringUtils.cpp
    external/YoutubeExplode/src/Utils/Time.cpp
    external/YoutubeExplode/src/Utils/Url.cpp
    external/YoutubeExplode/src/Utils/Xml.cpp
    external/YoutubeExplode/src/Videos/VideoClient.cpp
    external/YoutubeExplode/src/Videos/VideoController.cpp
    external/YoutubeExplode/src/Videos/ClosedCaptions/ClosedCaptions.cpp
    external/YoutubeExplode/src/Videos/Streams/MediaStream.cpp
    external/YoutubeExplode/src/Videos/Streams/StreamClient.cpp
    external/YoutubeExplode/src/Videos/Streams/StreamPrimitives.cpp
)

for rel in "${EXT_CXX_SRCS[@]}"; do
    src="$ROOT/$rel"
    safe="${rel//\//__}"
    obj="$OBJ/${safe}.o"
    OBJS+=("$obj")
    if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
        "$CXX" "${CXX_EXT_FLAGS[@]}" -c "$src" -o "$obj" &
        throttle $!
    fi
done

# 3. ShadeTube native C++ / Objective-C++ modules
APP_SRCS=(
    src/mac/main_mac.mm
    src/core/CrashHandler_mac.cpp
    src/core/Dispatcher_mac.mm
    src/core/Env.cpp
    src/core/FileName.cpp
    src/core/Http.cpp
    src/core/Http_mac.mm
    src/core/I18n.cpp
    src/core/Inflate.cpp
    src/core/Log.cpp
    src/core/MemoryStats_mac.cpp
    src/core/Paths_mac.mm
    src/core/Proxy.cpp
    src/core/ProxyProtocol.cpp
    src/core/Proxy_mac.mm
    src/core/Resources_mac.mm
    src/core/SafeFile.cpp
    src/core/Secret_mac.mm
    src/core/Settings.cpp
    src/core/ThreadPool.cpp
    src/core/Utf_mac.mm
    src/catalog/Models.cpp
    src/catalog/Credits.cpp
    src/musicbrainz/MusicBrainz.cpp
    src/musicbrainz/Net.cpp
    src/musicbrainz/Parse.cpp
    src/musicbrainz/LbRadio.cpp
    src/ytmusic/Parse.cpp
    src/ytmusic/YtMusic.cpp
    src/youtube/AltSource.cpp
    src/youtube/AltSource_mac.mm
    src/youtube/MatchService.cpp
    src/youtube/JsEngine.cpp
    src/youtube/SoundCloud.cpp
    src/youtube/VideoStreams.cpp
    src/youtube/OfficialVideo.cpp
    src/lyrics/Lyrics.cpp
    src/lyrics/LocalLyrics.cpp
    src/lyrics/Translate.cpp
    src/lyrics/LyricsSync.cpp
    src/lyrics/LrclibPublish.cpp
    src/lyrics/LyricSearch.cpp
    src/lyrics/SongFacts.cpp
    src/lyrics/Romanize.cpp
    src/lyrics/WordSources.cpp
    src/gfx/Bitmap_mac.mm
    src/gfx/Blur.cpp
    src/gfx/Canvas_mac.mm
    src/gfx/Device_mac.mm
    src/gfx/Icons_mac.mm
    src/gfx/ImageCache.cpp
    src/gfx/ImageDecode_mac.mm
    src/gfx/Text.cpp
    src/gfx/Text_mac.mm
    src/gfx/Types.cpp
    src/gfx/ThemeSpec.cpp
    src/gfx/Theme.cpp
    src/audio/AudioEngine.cpp
    src/audio/AutoMix.cpp
    src/audio/Crossfeed.cpp
    src/audio/Decoder.cpp
    src/audio/Decoder_mac.mm
    src/audio/Downloader.cpp
    src/audio/Equalizer.cpp
    src/audio/Fft.cpp
    src/audio/Fmp4Index.cpp
    src/audio/HttpStream_mac.mm
    src/audio/Key.cpp
    src/audio/KeyNotation.cpp
    src/audio/Limiter.cpp
    src/audio/LiveDecoder.cpp
    src/audio/LiveDecoder_mac.mm
    src/audio/LiveParsers.cpp
    src/audio/LiveStream.cpp
    src/audio/Matroska.cpp
    src/audio/MediaFeed.cpp
    src/audio/MiniaudioOutput.cpp
    src/audio/ParametricEq.cpp
    src/audio/Platform_linux.cpp
    src/audio/ProgressiveBuffer.cpp
    src/audio/ProgressiveBuffer_mac.mm
    src/audio/ReplayGain.cpp
    src/audio/Resampler.cpp
    src/audio/Spectrum.cpp
    src/audio/SpeechDsp.cpp
    src/audio/TagWriter.cpp
    src/audio/Tempo.cpp
    src/audio/TimeStretch.cpp
    src/audio/Track.cpp
    src/audio/VisualAnalysis.cpp
    src/audio/XiphCodecs.cpp
    src/audio/XiphDecoder.cpp
    src/audio/XiphTags.cpp
    src/recognize/Capture.cpp
    src/recognize/Capture_mac.mm
    src/recognize/Session.cpp
    src/recognize/Shazam.cpp
    src/recognize/Signature.cpp
    src/player/AudioCache.cpp
    src/player/Player.cpp
    src/player/Queues.cpp
    src/video/AudioAlign.cpp
    src/video/Soundtrack.cpp
    src/video/SyncScheduler.cpp
    src/video/VideoDecoder.cpp
    src/video/VideoDecoder_mac.mm
    src/video/VideoPlayer_mac.mm
    src/ui/Acrylic.cpp
    src/ui/Anim.cpp
    src/ui/Clipboard_mac.mm
    src/ui/Controls.cpp
    src/ui/FileDialog_mac.mm
    src/ui/HoldGesture.cpp
    src/ui/Layout.cpp
    src/ui/MacGlassChrome.mm
    src/ui/Micro.cpp
    src/ui/MicroPaint.cpp
    src/ui/NativeMenu_mac.mm
    src/ui/PageMotion.cpp
    src/ui/Platform_mac.mm
    src/ui/Popups.cpp
    src/ui/ScrollDemo.cpp
    src/ui/ScrollPhysics.cpp
    src/ui/TextBox.cpp
    src/ui/TextEdit.cpp
    src/ui/Widget.cpp
    src/ui/Window.cpp
    src/ui/Window_mac.mm
    src/app/AboutSettings.cpp
    src/app/Accounts.cpp
    src/app/AltSourceSettings.cpp
    src/app/App.cpp
    src/app/AppContext.cpp
    src/app/ArtistCountries.cpp
    src/app/ArtistEvents.cpp
    src/app/ArtistEventsUi.cpp
    src/app/ArtistPage.cpp
    src/app/Audiobooks.cpp
    src/app/AudiobooksPage.cpp
    src/app/AudioFocus.cpp
    src/app/AudioFocus_mac.cpp
    src/app/AudioFocusUi.cpp
    src/app/AudioSettings.cpp
    src/app/AutoEq.cpp
    src/app/Autostart_linux.cpp
    src/app/Autostart_mac.mm
    src/app/Blacklist.cpp
    src/app/Blend.cpp
    src/app/BlendPage.cpp
    src/app/Blends.cpp
    src/app/Bpm.cpp
    src/app/BpmStore.cpp
    src/app/BrowseModel.cpp
    src/app/BrowsePages.cpp
    src/app/BrowseWidgets.cpp
    src/app/CastDiscovery.cpp
    src/app/Casting.cpp
    src/app/CastMedia.cpp
    src/app/CastNet.cpp
    src/app/CastProtocol.cpp
    src/app/CastRenderer.cpp
    src/app/CatalogJson.cpp
    src/app/CatalogMatch.cpp
    src/app/CollapsingHeader.cpp
    src/app/CollectionPage.cpp
    src/app/CommandPalette.cpp
    src/app/Commands.cpp
    src/app/Components.cpp
    src/app/ConnectScreen.cpp
    src/app/ContentFilter.cpp
    src/app/ContentFilterUi.cpp
    src/app/CoverBackdrop.cpp
    src/app/CoverGradient.cpp
    src/app/Credits.cpp
    src/app/CreditsUi.cpp
    src/app/Daylist.cpp
    src/app/DiscordRpc.cpp
    src/app/Display.cpp
    src/app/DownloadRecords.cpp
    src/app/Downloads.cpp
    src/app/DownloadsPage.cpp
    src/app/DownloadSync.cpp
    src/app/DragDrop.cpp
    src/app/DroppedFiles.cpp
    src/app/EdgeLight.cpp
    src/app/EdgeLightUi.cpp
    src/app/GenreLookup.cpp
    src/app/Genres.cpp
    src/app/HeaderCollapse.cpp
    src/app/HeadphoneEqSettings.cpp
    src/app/HistoryImport.cpp
    src/app/HomeCustomize.cpp
    src/app/HomeLayout.cpp
    src/app/HomePage.cpp
    src/app/HomeWidgets.cpp
    src/app/Installer_linux.cpp
    src/app/Instance_mac.mm
    src/app/InternetRadio.cpp
    src/app/JamCrypto.cpp
    src/app/JamCrypto_mac.cpp
    src/app/JamInvite.cpp
    src/app/JamMqtt.cpp
    src/app/JamProtocol.cpp
    src/app/JamSync.cpp
    src/app/LegacySpotify.cpp
    src/app/LibrarySort.cpp
    src/app/LibraryView.cpp
    src/app/LinkOpener.cpp
    src/app/Links.cpp
    src/app/ListenStats.cpp
    src/app/LocalFilesPage.cpp
    src/app/LocalLibrary.cpp
    src/app/LoginWindow_mac.mm
    src/app/LyricSearch.cpp
    src/app/LyricsFullscreen.cpp
    src/app/LyricsPicker.cpp
    src/app/LyricsRender.cpp
    src/app/LyricsRomanization.cpp
    src/app/LyricsService.cpp
    src/app/LyricsShare.cpp
    src/app/LyricsSourceSettings.cpp
    src/app/LyricsSync.cpp
    src/app/LyricsBlur_mac.mm
    src/app/MacHelpers.mm
    src/app/MacMenu.mm
    src/app/MacMeshBackdrop.mm
    src/app/MacNotify.mm
    src/app/MatchPicker.cpp
    src/app/MaxCheck.cpp
    src/app/MaxTracks.cpp
    src/app/MemDemo.cpp
    src/app/MiniLayout.cpp
    src/app/MiniPlayer.cpp
    src/app/NetStream_mac.mm
    src/app/NetworkWatch_mac.mm
    src/app/NewReleases.cpp
    src/app/NowPlaying.cpp
    src/app/OfficialVideo.cpp
    src/app/OfficialVideoCache.cpp
    src/app/OverlayDemo.cpp
    src/app/PageTransition.cpp
    src/app/PageWidgets.cpp
    src/app/PlaybackSettings.cpp
    src/app/PlaylistDetails.cpp
    src/app/PlaylistEditing.cpp
    src/app/PlaylistIO.cpp
    src/app/PlaylistTransfer.cpp
    src/app/PodcastChapterList.cpp
    src/app/PodcastChapters.cpp
    src/app/PodcastExtras.cpp
    src/app/Podcasts.cpp
    src/app/PodcastsPage.cpp
    src/app/Preview.cpp
    src/app/PreviewSession.cpp
    src/app/PrivateSession.cpp
    src/app/PrivateSessionUi.cpp
    src/app/ProxySettings.cpp
    src/app/QueueSwitcher.cpp
    src/app/Radio.cpp
    src/app/RadioPage.cpp
    src/app/Recognition.cpp
    src/app/RecognizeUi.cpp
    src/app/RemoteApi.cpp
    src/app/RemoteAuth.cpp
    src/app/RemoteControl.cpp
    src/app/RemoteHttp.cpp
    src/app/RemoteServer.cpp
    src/app/RemoteState.cpp
    src/app/Router.cpp
    src/app/RuleLists.cpp
    src/app/RuleListsPage.cpp
    src/app/RuleSources.cpp
    src/app/ScrobbleImport.cpp
    src/app/Scrobbler.cpp
    src/app/SearchPage.cpp
    src/app/ServiceImport.cpp
    src/app/SettingsCards.cpp
    src/app/SettingsPage.cpp
    src/app/ShareCard.cpp
    src/app/Shell.cpp
    src/app/Shortcuts.cpp
    src/app/SmartLists.cpp
    src/app/SmartListsPage.cpp
    src/app/SmartMix.cpp
    src/app/SmartOrder.cpp
    src/app/SmartReorder.cpp
    src/app/SmartShuffle.cpp
    src/app/Smtc_mac.mm
    src/app/Snooze.cpp
    src/app/SongInfo.cpp
    src/app/SongInfoUi.cpp
    src/app/SongNotification.cpp
    src/app/SongNotifier_linux.cpp
    src/app/Source.cpp
    src/app/SponsorBlock.cpp
    src/app/SpotifyExport.cpp
    src/app/SpotifyExportUi.cpp
    src/app/StationMix.cpp
    src/app/Stations.cpp
    src/app/StationsUi.cpp
    src/app/StatsPage.cpp
    src/app/StreamQuality.cpp
    src/app/SyncRules.cpp
    src/app/SystemOpen_mac.mm
    src/app/SystemSettings.cpp
    src/app/TagEditor.cpp
    src/app/Taste.cpp
    src/app/TasteModel.cpp
    src/app/ThemeStore.cpp
    src/app/ThemeStudio.cpp
    src/app/ThemeStudioUi.cpp
    src/app/Together.cpp
    src/app/TogetherPanel.cpp
    src/app/TrackColumns.cpp
    src/app/Tray_mac.mm
    src/app/Updater.cpp
    src/app/VideoMode.cpp
    src/app/VideoView.cpp
    src/app/VideoWindow.cpp
    src/app/Visualizer.cpp
    src/app/WebSocketClient_mac.mm
    src/app/WinShell_linux.cpp
    src/app/WorldMap.cpp
    src/app/WorldMapView.cpp
    src/app/YearReview.cpp
    src/app/YearReviewView.cpp
    src/app/YtmHistory.cpp
    src/app/YtmHistoryUi.cpp
    src/app/YtmSync.cpp
    src/app/YtmSyncUi.cpp
)

for rel in "${APP_SRCS[@]}"; do
    src="$ROOT/$rel"
    safe="${rel//\//__}"
    obj="$OBJ/${safe}.o"
    OBJS+=("$obj")
    if [[ ! -f "$obj" || "$src" -nt "$obj" ]]; then
        if [[ "$rel" == *.mm ]]; then
            "$CXX" "${CXX_APP_FLAGS[@]}" -x objective-c++ -c "$src" -o "$obj" &
        else
            "$CXX" "${CXX_APP_FLAGS[@]}" -c "$src" -o "$obj" &
        fi
        throttle $!
    fi
done

wait_all

FRAMEWORKS=(
    -framework AppKit
    -framework AudioToolbox
    -framework AVFoundation
    -framework Carbon
    -framework CFNetwork
    -framework CoreAudio
    -framework CoreFoundation
    -framework CoreGraphics
    -framework CoreImage
    -framework CoreMedia
    -framework CoreServices
    -framework CoreText
    -framework CoreVideo
    -framework Foundation
    -framework ImageIO
    -framework IOKit
    -framework IOSurface
    -framework MediaPlayer
    -framework Metal
    -framework MetalKit
    -framework Network
    -framework QuartzCore
    -framework Security
    -framework ServiceManagement
    -framework UniformTypeIdentifiers
    -framework UserNotifications
    -framework VideoToolbox
    -framework WebKit
)

"$CXX" -isysroot "$SDK" -mmacosx-version-min=26.0 -fobjc-arc "${OBJS[@]}" "${FRAMEWORKS[@]}" -o "$MACOS/ShadeTube"

sed 's/\$(EXECUTABLE_NAME)/ShadeTube/g; s/\$(MACOSX_DEPLOYMENT_TARGET)/26.0/g' "$ROOT/src/mac/Info.plist" > "$CONTENTS/Info.plist"
rm -rf "$RESOURCES/assets"
cp -R "$ROOT/assets" "$RESOURCES/assets"
if [[ -d "$ROOT/shade.icon" ]]; then
    ICON_CACHE="$OUT/icon-cache"
    mkdir -p "$ICON_CACHE"
    if [[ ! -f "$ICON_CACHE/Assets.car" || "$ROOT/shade.icon/icon.json" -nt "$ICON_CACHE/Assets.car" ]]; then
        xcrun actool "$ROOT/shade.icon" --compile "$ICON_CACHE" --app-icon shade \
            --enable-on-demand-resources NO --development-region en --target-device mac \
            --platform macosx --minimum-deployment-target 26.0 \
            --output-partial-info-plist "$ICON_CACHE/partial.plist" >/dev/null
    fi
    cp -f "$ICON_CACHE/Assets.car" "$ICON_CACHE/shade.icns" "$RESOURCES/"
fi
codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true

echo "Built $APP successfully."
