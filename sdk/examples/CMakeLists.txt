cmake_minimum_required(VERSION 3.22)
project(zskernel_sdk_example LANGUAGES CXX)

# Configure with the NDK toolchain and
# -Dzskernel_DIR=/path/to/installed/sdk/lib/cmake/zskernel.
find_package(zskernel CONFIG REQUIRED)
add_executable(dfm_example basic.cpp)
target_link_libraries(dfm_example PRIVATE zskernel::sdk)
