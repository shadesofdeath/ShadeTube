# Song preview: the press-and-hold gesture (ui/HoldGesture) and the session state machine (app/PreviewSession) stepped
# with explicit times and a fake player, the start point, then a real Player (AudioEngine + WASAPI at volume 0) on
# generated WAVs: the preview voice holds and resumes the current track. Compiles the standalone files directly.
# Linux: the gesture (ui/HoldGesture, on gfx's types) only once gfx builds there.
add_executable(preview_test preview_test.cpp ${CMAKE_SOURCE_DIR}/src/app/PreviewSession.cpp)
target_link_libraries(preview_test PRIVATE st_player st_catalog st_core)
if(WIN32 OR ST_LINUX_gfx)
    target_sources(preview_test PRIVATE ${CMAKE_SOURCE_DIR}/src/ui/HoldGesture.cpp)
    target_compile_definitions(preview_test PRIVATE ST_PREVIEW_GESTURE)
endif()
if(WIN32)
    target_link_libraries(preview_test PRIVATE mfplat mfreadwrite mfuuid ole32)
endif()
