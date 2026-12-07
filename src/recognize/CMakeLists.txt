# st_recognize: song recognition ("Şarkıyı tanı"): what plays on this PC (WASAPI loopback / PulseAudio monitor) or in
# the room (the microphone) -> a Shazam-format signature -> the recognition service's answer. Only the signature leaves
# the machine.
add_library(st_recognize STATIC
    Signature.cpp Signature.h     # spectral peaks of 16 kHz mono audio, Shazam's binary signature format (pure)
    Shazam.cpp Shazam.h           # the recognition request and its JSON answer
    Capture.cpp Capture.h         # system sound / microphone capture -> 16 kHz mono (conversion, level)
    Session.cpp Session.h         # one listening run: capture, growing signatures, requests (its own thread)
)
if(WIN32)
    target_sources(st_recognize PRIVATE Capture_win.cpp)   # WASAPI process / endpoint loopback, microphone
    target_link_libraries(st_recognize PUBLIC st_core PRIVATE st_audio ole32 avrt mmdevapi)
elseif(ST_ANDROID)
    target_sources(st_recognize PRIVATE Capture_android.cpp) # AAudio: the microphone
    target_link_libraries(st_recognize PUBLIC st_core PRIVATE st_audio aaudio)
elseif(ST_MAC)
    # The microphone through miniaudio's Core Audio backend, AVFoundation for its permission; the system sound through a
    # Core Audio process tap.
    target_sources(st_recognize PRIVATE Capture_mac.mm)
    set_source_files_properties(Capture_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(st_recognize PUBLIC st_core PRIVATE st_audio miniaudio "-framework Foundation" "-framework AVFoundation" "-framework CoreAudio")
else()
    pkg_check_modules(ST_PULSE_SIMPLE REQUIRED IMPORTED_TARGET libpulse-simple libpulse)
    target_sources(st_recognize PRIVATE Capture_linux.cpp)   # libpulse-simple: the default sink's monitor, the default source
    target_link_libraries(st_recognize PUBLIC st_core PRIVATE st_audio PkgConfig::ST_PULSE_SIMPLE)
endif()
