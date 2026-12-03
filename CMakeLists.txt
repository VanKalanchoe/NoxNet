cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendors/vcpkg/scripts/buildsystems/vcpkg.cmake")
    set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/vendors/vcpkg/scripts/buildsystems/vcpkg.cmake" CACHE STRING "Vcpkg toolchain file")
endif()

project(NoxNet VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_GENERATOR MATCHES "Visual Studio")
    set(CMAKE_VS_GLOBALS "UseMultiToolTask=true" "EnforceProcessCountAcrossBuilds=true")
endif()
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/MP>)
endif()

option(NOXNET_BUILD_TESTS "Build standalone NoxNetTest executable" ON)

# -----------------------------------------------------------------------------
# Third-Party Dependencies
# -----------------------------------------------------------------------------
find_package(Threads REQUIRED)
find_package(glm CONFIG REQUIRED)
find_package(GameNetworkingSockets CONFIG REQUIRED)

if(TARGET GameNetworkingSockets::GameNetworkingSockets)
    set(NOXNET_GNS_TARGET GameNetworkingSockets::GameNetworkingSockets)
elseif(TARGET GameNetworkingSockets::GameNetworkingSockets_s)
    set(NOXNET_GNS_TARGET GameNetworkingSockets::GameNetworkingSockets_s)
elseif(TARGET GameNetworkingSockets::shared)
    set(NOXNET_GNS_TARGET GameNetworkingSockets::shared)
elseif(TARGET GameNetworkingSockets::static)
    set(NOXNET_GNS_TARGET GameNetworkingSockets::static)
else()
    message(FATAL_ERROR "GameNetworkingSockets target not found.")
endif()

# -----------------------------------------------------------------------------
# Core NoxNet Static Library
# -----------------------------------------------------------------------------
file(GLOB_RECURSE NOXNET_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/NoxNet/*.h"
)
file(GLOB_RECURSE NOXNET_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
)

add_library(NoxNet STATIC ${NOXNET_HEADERS} ${NOXNET_SOURCES})
add_library(NoxNet::Core ALIAS NoxNet)
add_library(NoxNet::NoxNet ALIAS NoxNet)

target_include_directories(NoxNet
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_features(NoxNet PUBLIC cxx_std_20)

target_compile_definitions(NoxNet
    PUBLIC
        GLM_FORCE_EXPLICIT_CTOR
        GLM_FORCE_RADIANS
        GLM_FORCE_DEPTH_ZERO_TO_ONE
        GLM_ENABLE_EXPERIMENTAL
    PRIVATE
        $<$<BOOL:${WIN32}>:NOMINMAX>
        $<$<BOOL:${WIN32}>:WIN32_LEAN_AND_MEAN>
        _CRT_SECURE_NO_WARNINGS
)

target_link_libraries(NoxNet
    PUBLIC
        glm::glm
    PRIVATE
        ${NOXNET_GNS_TARGET}
        Threads::Threads
)

# -----------------------------------------------------------------------------
# Standalone Test Suite (tests/NoxNetTest)
# -----------------------------------------------------------------------------
if(NOXNET_BUILD_TESTS)
    enable_testing()
    add_executable(NoxNetTest tests/NoxNetTest/main.cpp)
    target_link_libraries(NoxNetTest PRIVATE NoxNet::NoxNet)
    target_compile_features(NoxNetTest PRIVATE cxx_std_20)
    target_compile_definitions(NoxNetTest PRIVATE
        $<$<BOOL:${WIN32}>:NOMINMAX>
        $<$<BOOL:${WIN32}>:WIN32_LEAN_AND_MEAN>
        _CRT_SECURE_NO_WARNINGS
    )

    if(WIN32)
        add_custom_command(TARGET NoxNetTest POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_RUNTIME_DLLS:NoxNetTest>
                $<TARGET_FILE_DIR:NoxNetTest>
            COMMAND_EXPAND_LISTS
        )
    endif()

    add_test(NAME NoxNetTest COMMAND NoxNetTest)
endif()
