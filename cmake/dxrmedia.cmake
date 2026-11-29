# The DisplayXR stereo media format library (format v1: what DisplayXR Camera writes),
# from its public repo, pinned to a tag: https://github.com/DisplayXR/displayxr-media
# Included by the desktop root CMakeLists.txt and android/src/main/cpp/CMakeLists.txt.
# Local dev against a checkout: -DDXRMEDIA_SOURCE_DIR=/path/to/displayxr-media
# As a subproject only the `dxrmedia` static library is built (its tests and tools are off).
set(DXRMEDIA_GIT_TAG "v1.1.0" CACHE STRING "displayxr-media tag")
set(DXRMEDIA_SOURCE_DIR "" CACHE PATH "local displayxr-media checkout (overrides the tag)")
if(NOT TARGET dxrmedia)
    if(DXRMEDIA_SOURCE_DIR)
        add_subdirectory(${DXRMEDIA_SOURCE_DIR} ${CMAKE_BINARY_DIR}/dxrmedia)
        set(dxrmedia_SOURCE_DIR ${DXRMEDIA_SOURCE_DIR})
    else()
        include(FetchContent)
        FetchContent_Declare(dxrmedia
            GIT_REPOSITORY https://github.com/DisplayXR/displayxr-media.git
            GIT_TAG ${DXRMEDIA_GIT_TAG}
            GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(dxrmedia)
    endif()
endif()
