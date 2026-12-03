#pragma once
// Whether video mode (the song's music video, docs/DEVELOPMENT.md) exists on this platform. Windows: yes (Media
// Foundation decoding on gfx's D3D11 device). Linux: not yet - the window side does not draw the picture there, and the
// app offers no way into video mode (no button, shortcut or setting) while this is false. Header-only, so code on both
// platforms can ask.
namespace st::video {

#ifdef _WIN32
inline constexpr bool kAvailable = true;
#else
inline constexpr bool kAvailable = false;
#endif

// Whether st_video's decoding side works here: VideoDecoder / VideoPlayer give the frame for the audio clock, the
// official-video soundtrack and alignment run. Windows: Media Foundation. Linux: FFmpeg in software, BGRA pictures in
// memory (VideoPlayer::Picture) that the window side still has to draw; kAvailable follows once it does.
inline constexpr bool kDecoderAvailable = true;

} // namespace st::video
