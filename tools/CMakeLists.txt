foreach(t unlzss machoinfo img3dump)
    add_executable(${t} ${t}.c)
    target_link_libraries(${t} emucore)
endforeach()
add_executable(iphone1 iphone1.c)
target_link_libraries(iphone1 emucore)

if(IPHONE1_SDL_TARGET)
    add_executable(iphone1_sdl iphone1_sdl.c iphone1_camera.c iphone1_guestfs.c iphone1_installer.c)
    target_compile_definitions(iphone1_sdl PRIVATE SDL_MAIN_HANDLED)
    target_link_libraries(iphone1_sdl PRIVATE emucore ${IPHONE1_SDL_TARGET})
    if(APPLE)
        # CMake's Objective-C language module is inconsistent on the
        # macOS-hosted cross project. Compile the one AVFoundation bridge
        # with the same Apple Clang toolchain as an explicit object step.
        set(IPHONE1_CAMERA_OBJC_OBJECT "${CMAKE_CURRENT_BINARY_DIR}/iphone1_camera_objc.o")
        set(IPHONE1_CAMERA_OBJC_FLAGS -x objective-c -fobjc-arc -fblocks)
        foreach(_arch IN LISTS CMAKE_OSX_ARCHITECTURES)
            list(APPEND IPHONE1_CAMERA_OBJC_FLAGS -arch "${_arch}")
        endforeach()
        if(CMAKE_OSX_DEPLOYMENT_TARGET)
            list(APPEND IPHONE1_CAMERA_OBJC_FLAGS
                 "-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
        endif()
        if(CMAKE_OSX_SYSROOT)
            list(APPEND IPHONE1_CAMERA_OBJC_FLAGS -isysroot "${CMAKE_OSX_SYSROOT}")
        endif()
        add_custom_command(
            OUTPUT "${IPHONE1_CAMERA_OBJC_OBJECT}"
            COMMAND "${CMAKE_C_COMPILER}" ${IPHONE1_CAMERA_OBJC_FLAGS}
                    -c "${CMAKE_CURRENT_SOURCE_DIR}/iphone1_camera.m"
                    -o "${IPHONE1_CAMERA_OBJC_OBJECT}"
            DEPENDS iphone1_camera.m iphone1_camera.h
            COMMENT "Compiling the native AVFoundation camera bridge"
            VERBATIM
        )
        set_source_files_properties("${IPHONE1_CAMERA_OBJC_OBJECT}"
            PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)
        target_sources(iphone1_sdl PRIVATE "${IPHONE1_CAMERA_OBJC_OBJECT}")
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

add_executable(test_iphone1_guestfs tests/guestfs.c iphone1_guestfs.c)
add_test(NAME test_iphone1_guestfs COMMAND test_iphone1_guestfs)
add_subdirectory(legacy_services/guest_http)
