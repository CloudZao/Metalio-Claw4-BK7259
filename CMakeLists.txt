# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

include($ENV{ARMINO_TOOLS_PATH}/build_tools/cmake/project.cmake)

# Project-local component overrides (same-name components win over the SDK
# copy): bk_modem here is the NT26-PPP-patched fork from the xingzhi-ai-bk7259
# reference project.
set(EXTRA_COMPONENTS_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/ap/components
)

project(xingzhi-ai-395)
