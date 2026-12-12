project(win-test)

add_executable(win-test WIN32)

target_sources(win-test PRIVATE test.cpp)

target_link_libraries(win-test PRIVATE OBS::libobs)

set_target_properties(win-test PROPERTIES FOLDER "tests and examples")

define_graphic_modules(win-test)

add_executable(raster-timing-test raster-timing-test.cpp)
target_link_libraries(raster-timing-test PRIVATE OBS::libobs)
add_test(NAME raster-timing-test COMMAND raster-timing-test)
