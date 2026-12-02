#pragma once
// Whether video mode (the song's music video, docs/DEVELOPMENT.md) exists on this platform. Windows: yes (Media
// Foundation decoding on gfx's D3D11 device). Linux: not yet - st_video is not built there, and the app offers no way
// into video mode (no button, shortcut or setting) while this is false. Header-only, so code on both platforms can ask.
namespace st::video {

#ifdef _WIN32
inline constexpr bool kAvailable = true;
#else
inline constexpr bool kAvailable = false;
#endif

} // namespace st::video
