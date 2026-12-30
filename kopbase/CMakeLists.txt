# KOP 管线基线（Rust，经 Corrosion）：通用调度、缓冲/节点/通道模型、
# 有界队列、时钟与稳定 C ABI。不是 daemon，也不是 KOPAW/KOPMS 私有库。
corrosion_import_crate(
    MANIFEST_PATH ${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml
    CRATE_TYPES staticlib)

add_library(kop-base-abi INTERFACE)
target_include_directories(kop-base-abi INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/abi/include)
target_link_libraries(kop-base-abi INTERFACE kop_base)

if(BUILD_TESTING)
    add_executable(kop-base-abi-test tests/kop_base_abi_test.cpp)
    target_link_libraries(kop-base-abi-test PRIVATE kop-base-abi)
    add_test(NAME kopbase-abi COMMAND kop-base-abi-test)

    add_executable(kop-base-abi-c-test tests/kop_base_abi_c_test.c)
    target_link_libraries(kop-base-abi-c-test PRIVATE kop-base-abi)
    add_test(NAME kopbase-abi-c COMMAND kop-base-abi-c-test)
endif()
