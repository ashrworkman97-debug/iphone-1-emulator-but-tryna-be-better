foreach(t unlzss machoinfo img3dump)
    add_executable(${t} ${t}.c)
    target_link_libraries(${t} emucore)
endforeach()
add_executable(iphone1 iphone1.c)
target_link_libraries(iphone1 emucore)

if(IPHONE1_SDL_TARGET)
    add_executable(iphone1_sdl iphone1_sdl.c iphone1_camera.c)
    target_compile_definitions(iphone1_sdl PRIVATE SDL_MAIN_HANDLED)
    target_link_libraries(iphone1_sdl PRIVATE emucore ${IPHONE1_SDL_TARGET})
    if(APPLE)
        enable_language(OBJC)
        target_sources(iphone1_sdl PRIVATE iphone1_camera.m)
        set_source_files_properties(iphone1_camera.m PROPERTIES COMPILE_FLAGS "-fobjc-arc")
        target_link_libraries(iphone1_sdl PRIVATE
            "-framework AVFoundation"
            "-framework Foundation"
            "-framework CoreMedia"
            "-framework CoreVideo"
        )
    endif()
endif()

add_executable(test_iphone1_input tests/input.c)
target_link_libraries(test_iphone1_input emucore)
add_test(NAME test_iphone1_input COMMAND test_iphone1_input)
add_subdirectory(legacy_services/guest_http)
