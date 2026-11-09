cmake_minimum_required(VERSION 3.10)

project(slick-queue
        VERSION 2.4.0
        DESCRIPTION "C++ lock-free MPMC and SPSC queues"
        LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)

# Options:
option(BUILD_SLICK_QUEUE_TESTS "Build tests" ${PROJECT_IS_TOP_LEVEL})
# Instruments the test binary (and the GoogleTest it links) with AddressSanitizer. The
# library is header-only, so this is how its code gets checked; slick::queue itself never
# carries the flags, and consumers are unaffected.
option(SLICK_QUEUE_ENABLE_ASAN "Build tests with AddressSanitizer" OFF)

if(SLICK_QUEUE_ENABLE_ASAN AND NOT BUILD_SLICK_QUEUE_TESTS)
    message(WARNING "SLICK_QUEUE_ENABLE_ASAN only instruments the tests; it has no effect "
                    "with BUILD_SLICK_QUEUE_TESTS=OFF")
endif()

find_package(slick-shm CONFIG QUIET)

if (NOT slick-shm_FOUND)
    include(FetchContent)

    # Disable slick-shm tests and examples, but allow installation
    set(SLICK_SHM_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SLICK_SHM_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-shm
        GIT_REPOSITORY https://github.com/SlickQuant/slick-shm.git
        GIT_TAG v0.1.6
    )
    FetchContent_MakeAvailable(slick-shm)
else()
    message(STATUS "Found slick-shm ${slick-shm_VERSION}: ${slick-shm_DIR}")
endif()

add_library(slick-queue INTERFACE)
add_library(slick::queue ALIAS slick-queue)
# For backward compatibility with older versions
add_library(slick_queue ALIAS slick-queue)
add_library(slick::slick_queue ALIAS slick-queue)

target_include_directories(slick-queue INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
set_target_properties(slick-queue PROPERTIES EXPORT_NAME queue)

target_link_libraries(slick-queue INTERFACE slick::shm)
if(UNIX AND NOT APPLE)
    target_link_libraries(slick-queue INTERFACE rt atomic)
endif()

if(BUILD_SLICK_QUEUE_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Installation rules
install(DIRECTORY include/ DESTINATION include)

# Generate and install CMake config files for vcpkg compatibility
include(CMakePackageConfigHelpers)

# Create the config file
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/slick-queueConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/slick-queueConfig.cmake"
    INSTALL_DESTINATION lib/cmake/slick-queue
)

# Create the version file
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/slick-queueConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

# Install the config files
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/slick-queueConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/slick-queueConfigVersion.cmake"
    DESTINATION lib/cmake/slick-queue
)

# Install the target
install(TARGETS slick-queue
    EXPORT slick-queueTargets
)

# Install the export set
install(EXPORT slick-queueTargets
    FILE slick-queueTargets.cmake
    NAMESPACE slick::
    DESTINATION lib/cmake/slick-queue
)

message(STATUS "${PROJECT_NAME}: ${PROJECT_VERSION}")
