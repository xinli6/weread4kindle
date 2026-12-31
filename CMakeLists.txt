cmake_minimum_required(VERSION 3.16)
project(weread4kindle VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(TARGET_KINDLE "Build for Kindle Voyage (Linux /dev/fb0 + evdev)" OFF)
option(USE_FREETYPE "Use FreeType2 for font rasterization" ON)

set(CORE_SOURCES
    src/core/log.cpp
    src/core/config.cpp
    src/core/json.cpp
    src/render/canvas.cpp
    src/render/image.cpp
    src/render/pdf_writer.cpp
    src/render/qrcode.cpp
    src/render/font_engine.cpp
    src/render/paginator.cpp
    src/weread/crypto.cpp
    src/weread/http_client.cpp
    src/weread/auth.cpp
    src/weread/api.cpp
    src/weread/dict_service.cpp
    src/weread/dict_wifi_server.cpp
    src/weread/download_manager.cpp
    src/weread/sync.cpp
    src/ui/app.cpp
    src/ui/login_view.cpp
    src/ui/pinyin_engine.cpp
    src/ui/pinyin_keyboard.cpp
    src/ui/search_view.cpp
    src/ui/shelf_view.cpp
    src/ui/profile_view.cpp
    src/ui/reader_view.cpp
)

file(GLOB GOOGLEPINYIN_SOURCES third_party/googlepinyin/src/*.cpp)
add_library(googlepinyin STATIC ${GOOGLEPINYIN_SOURCES})
target_include_directories(googlepinyin PUBLIC third_party/googlepinyin/include)
target_compile_options(googlepinyin PRIVATE -w)

if(TARGET_KINDLE)
    list(APPEND HAL_SOURCES
        src/hal/kindle_display.cpp
        src/hal/kindle_input.cpp
    )
else()
    list(APPEND HAL_SOURCES
        src/hal/sim_display.cpp
        src/hal/sim_input.cpp
    )
endif()

add_library(weread_core STATIC ${CORE_SOURCES} ${HAL_SOURCES})
target_include_directories(weread_core PUBLIC src)

if(TARGET_KINDLE)
    target_compile_definitions(weread_core PUBLIC TARGET_KINDLE=1)
else()
    target_compile_definitions(weread_core PUBLIC TARGET_SIM=1)
endif()

find_package(CURL REQUIRED)
find_package(ZLIB REQUIRED)
target_link_libraries(weread_core PUBLIC CURL::libcurl ZLIB::ZLIB googlepinyin)

if(USE_FREETYPE)
    find_package(Freetype REQUIRED)
    target_compile_definitions(weread_core PUBLIC HAVE_FREETYPE=1)
    target_link_libraries(weread_core PUBLIC Freetype::Freetype)
endif()

find_package(Threads REQUIRED)
target_link_libraries(weread_core PUBLIC Threads::Threads)

add_executable(weread4kindle src/main.cpp)
target_link_libraries(weread4kindle PRIVATE weread_core)

add_executable(weread_cli src/tools/weread_cli.cpp)
target_link_libraries(weread_cli PRIVATE weread_core)

enable_testing()
add_executable(weread_tests tests/unit_tests.cpp)
target_link_libraries(weread_tests PRIVATE weread_core)
add_test(NAME weread_tests COMMAND weread_tests)
