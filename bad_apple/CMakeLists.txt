cmake_minimum_required(VERSION 3.22)

set(EXTRA_COMPONENT_DIRS
    ../middleware/board
    ../middleware/max98357a
    ../middleware/mcp23017
    ../middleware/pcf85063a
    ../middleware/player
    ../middleware/power
    ../middleware/sdcard
    ../middleware/st75256
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bad_apple)
