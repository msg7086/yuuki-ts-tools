cmake_minimum_required(VERSION 3.20)
project(ts_tools VERSION 0.1.2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
set(ARIBCC_NO_RENDERER ON CACHE BOOL "Decode only" FORCE)
set(ARIBCC_BUILD_TESTS OFF CACHE BOOL "Build dependency tests" FORCE)
set(ARIBCC_SHARED_LIBRARY OFF CACHE BOOL "Static dependency" FORCE)
FetchContent_Declare(aribcaption
    GIT_REPOSITORY https://github.com/xqq/libaribcaption.git
    GIT_TAG 27cf3cab26084d636905335d92c375ecbc3633ea)
FetchContent_MakeAvailable(aribcaption)
# Only the two CLI programs are installed. Link dependencies still build normally.
set_property(DIRECTORY "${aribcaption_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)

# Use our extended DRCS table in the decoder for both plain and formatted captions.
set_source_files_properties("${aribcaption_SOURCE_DIR}/src/decoder/b24_drcs_conv.cpp"
    TARGET_DIRECTORY aribcaption PROPERTIES HEADER_FILE_ONLY ON)
target_sources(aribcaption PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/b24_drcs_conv.cpp")

add_library(tinyxml2 STATIC third_party/tinyxml2/tinyxml2.cpp)
target_include_directories(tinyxml2 PUBLIC third_party/tinyxml2)
add_library(tst_core STATIC src/input_files.cpp src/transport.cpp src/mmts.cpp src/cli_io.cpp src/check.cpp)
add_library(tst_subtitles STATIC src/subtitles.cpp src/ttml.cpp src/formatting.cpp)
target_link_libraries(tst_subtitles PUBLIC tst_core aribcaption::aribcaption PRIVATE tinyxml2)
add_executable(tst src/tst.cpp src/catalog.cpp src/video_probe.cpp src/audio_probe.cpp src/raw_join.cpp src/bdmv.cpp src/bd_demux.cpp src/bluray_pcm.cpp src/elementary.cpp src/delay.cpp)
target_link_libraries(tst PRIVATE tst_core)
add_executable(ts2ass src/main.cpp)
target_link_libraries(ts2ass PRIVATE tst_subtitles)
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    include(CheckCXXSourceCompiles)
    function(check_macos_float_from_chars)
        set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            string(APPEND CMAKE_REQUIRED_FLAGS " -Werror=unguarded-availability")
        endif()
        # The SDK or deployment target may change in an existing build directory.
        unset(TS_TOOLS_HAS_FLOAT_FROM_CHARS CACHE)
        check_cxx_source_compiles([=[
            #include <charconv>
            int main(int, char** argv) {
                double value;
                return static_cast<int>(std::from_chars(argv[0], argv[0] + 1, value).ec);
            }
        ]=] TS_TOOLS_HAS_FLOAT_FROM_CHARS)
        if(NOT TS_TOOLS_HAS_FLOAT_FROM_CHARS)
            target_compile_definitions(tst_subtitles PRIVATE TS_TOOLS_USE_STRTOD_L)
        endif()
    endfunction()
    check_macos_float_from_chars()
endif()
foreach(target tst_core tst_subtitles tst ts2ass)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /utf-8 /MP1)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endforeach()
if(MINGW)
    foreach(target tst ts2ass)
        target_link_options(${target} PRIVATE -municode -static)
    endforeach()
endif()
install(TARGETS tst ts2ass RUNTIME DESTINATION bin)
