# The JavaScript engine of signed-in manifests (youtube/JsEngine, QuickJS-ng): results, the kept player context, the
# deadlines, cancellation and trim() not waiting for a running evaluation. Offline, no network.
add_executable(jsengine_test jsengine_test.cpp ${CMAKE_SOURCE_DIR}/src/youtube/JsEngine.cpp)
target_link_libraries(jsengine_test PRIVATE quickjs_ng st_core)
