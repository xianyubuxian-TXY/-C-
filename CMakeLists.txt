cmake_minimum_required(VERSION 3.10)
project(ConnectionPool)

# 使用 C++11
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 查找系统安装的 GTest
find_package(GTest REQUIRED)         # 需要先安装 libgtest-dev 并编译 .a 放到 /usr/lib
find_package(Threads REQUIRED)

# 包含根目录，以便 test 目录中的代码能找到 connection_pool_pure.hpp
include_directories(${CMAKE_SOURCE_DIR}/src)

# 添加 test 子目录
add_subdirectory(test)
