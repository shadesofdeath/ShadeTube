#pragma once
// Whether video mode (the song's music video, docs/DEVELOPMENT.md) exists on this platform. Windows: Media Foundation
// decoding on gfx's D3D11 device. Linux: FFmpeg decoding in software, the pictures drawn through cairo by app/VideoMode
// (3.84). While this is false the app offers no way into video mode (no button, shortcut or setting). Header-only, so
// code on both platforms can ask.
namespace st::video {

inline constexpr bool kAvailable = true;

// Whether st_video's decoding side works here: VideoDecoder / VideoPlayer give the frame for the audio clock, the
// official-video soundtrack and alignment run. Windows: Media Foundation. Linux: FFmpeg in software, BGRA pictures in
// memory (VideoPlayer::Picture), which app/VideoMode copies into a cairo bitmap per new frame.
inline constexpr bool kDecoderAvailable = true;

} // namespace st::video
