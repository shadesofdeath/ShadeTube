# Undoing "Sırayı temizle" (player::Player::restoreOrder) on a real Player with generated silent WAVs at volume 0.
# Linux: once st_audio builds there.
if(WIN32 OR TARGET st_audio)
    add_executable(queueundo_test queueundo_test.cpp)
    target_link_libraries(queueundo_test PRIVATE st_player st_catalog st_core
                          "$<$<PLATFORM_ID:Windows>:mfplat;mfreadwrite;mfuuid;ole32>")
endif()
