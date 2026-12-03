# Customize Home's layout (app/HomeLayout), snoozed songs (app/Snooze), the private session (app/PrivateSession) and
# the headphones / calls rules (app/AudioFocus): the sources are compiled in directly.
add_executable(homecontrols_test homecontrols_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/HomeLayout.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Snooze.cpp
    ${CMAKE_SOURCE_DIR}/src/app/PrivateSession.cpp
    ${CMAKE_SOURCE_DIR}/src/app/AudioFocus.cpp)
target_link_libraries(homecontrols_test PRIVATE st_catalog st_core "$<$<PLATFORM_ID:Windows>:ole32>")
