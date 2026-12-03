# AutoMix (audio/AutoMix): beat grids, mix plans, crossover / gain / tempo curves and offline-rendered transitions of
# synthetic songs (beat alignment in ms, bass swap, level); `engine`: the real AudioEngine on generated WAV files (an
# AutoMix heard through the waveform tap, crossfades into a too-short and an empty song). `--out <dir>` writes WAVs.
add_executable(automix_test automix_test.cpp)
target_link_libraries(automix_test PRIVATE st_audio st_core)
if(WIN32)
    target_link_libraries(automix_test PRIVATE mfplat mfreadwrite mfuuid ole32)
endif()
