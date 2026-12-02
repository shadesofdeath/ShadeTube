# User files (core/SafeFile: power cuts, damaged / locked files, save order; core/Settings through it), file names
# (core/FileName), the download records (app/DownloadRecords, standalone: compiled straight in) and the exit's wait for
# the worker pool (core/ThreadPool::waitIdle with a slow fake download). Offline, a per-process temp folder.
add_executable(userdata_test userdata_test.cpp ${CMAKE_SOURCE_DIR}/src/app/DownloadRecords.cpp
                             ${CMAKE_SOURCE_DIR}/src/app/CatalogJson.cpp)
target_link_libraries(userdata_test PRIVATE st_catalog st_core)
