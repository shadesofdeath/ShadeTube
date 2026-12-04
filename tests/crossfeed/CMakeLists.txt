# Headphone crossfeed (audio/Crossfeed, offline): the presets against libbs2b's levels, the centre kept, the analytic cross
# feed and delay, float safety, click-free ramps, the corner at every sample rate. `engine`: the real AudioEngine at
# volume 0 with the crossfeed switched while it plays (needs an audio device).
add_executable(crossfeed_test crossfeed_test.cpp)
target_link_libraries(crossfeed_test PRIVATE st_audio st_core)
