cmake_minimum_required(VERSION 3.16)

find_package(GTest CONFIG REQUIRED)

add_executable(shared_test main.cpp name_expression_test.cpp unicodestring_test.cpp
                           winapi_test.cpp win32_shm_test.cpp nt_case_test.cpp
                           vfs_tree_base_test.cpp vfs_tree_delta_test.cpp
                           vfs_namespace_test.cpp)
usvfs_set_test_properties(shared_test)
target_link_libraries(shared_test PRIVATE test_utils GTest::gtest GTest::gtest_main)
