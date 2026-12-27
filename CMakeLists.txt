cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{FW_VERSION} AND NOT "$ENV{FW_VERSION}" STREQUAL "")
    set(PROJECT_VER "$ENV{FW_VERSION}")
else()
    set(PROJECT_VER "1.1.0")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(wifi_neopixel)
