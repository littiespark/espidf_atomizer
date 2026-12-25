cmake_minimum_required(VERSION 3.16)

set(IDF_TARGET esp32s3 CACHE STRING "Target MCU")
set(PROJECT_VER "V0.4.1_20261224")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(espidf_atomizer)
