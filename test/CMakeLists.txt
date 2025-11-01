# test/CMakeLists.txt
# 这是 test 子目录下的 CMakeLists 专门用于编译并运行单元测试

# 查找 GTest 包（在根目录已成功 find_package）
# GTest::gtest_main 提供 main() 实现
add_executable(test_connection_pool
    test_connection_pool.cpp
)

# 将根目录的头文件路径加入 include 路径
target_include_directories(test_connection_pool PRIVATE
    ${CMAKE_SOURCE_DIR}
)

# 链接 GTest 和 pthread
target_link_libraries(test_connection_pool PRIVATE
    GTest::gtest_main
    Threads::Threads
)

# 启用 CTest 并注册测试
enable_testing()
add_test(NAME ConnectionPoolTests
    COMMAND test_connection_pool
)
