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
elseif(ST_MAC)
    target_sources(st_recognize PRIVATE Capture_mac.cpp)     # not implemented yet (start() -> NoDevice)
    target_link_libraries(st_recognize PUBLIC st_core PRIVATE st_audio)
else()
    pkg_check_modules(ST_PULSE_SIMPLE REQUIRED IMPORTED_TARGET libpulse-simple libpulse)
    target_sources(st_recognize PRIVATE Capture_linux.cpp)   # libpulse-simple: the default sink's monitor, the default source
    target_link_libraries(st_recognize PUBLIC st_core PRIVATE st_audio PkgConfig::ST_PULSE_SIMPLE)
endif()
