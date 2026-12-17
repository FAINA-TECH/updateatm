cmake_minimum_required(VERSION 3.16)

# Firmware version reported to the server and compared by OTA. Bump on every
# release and publish the same string in <UPDATE_URL>/idf_version.txt.
set(PROJECT_VER "1.0.0")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(atm_idf)
