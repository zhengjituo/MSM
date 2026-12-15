add_library(module_storage STATIC
    module_storage.cpp
    kafka_publisher.cpp
)
# librdkafka 1.8.0（厂商 3rd_library 自带，task 027.3）：
# C++ 绑定在前、C 核心在后（静态库依赖顺序）；
# 厂商构建带 zlib/OpenSSL/LZ4 编译选项，运行库从系统找
# （lz4 无 dev 符号链接的机器上按版本化 .so.1 名精确匹配）
find_library(MSM_RDKAFKA_Z NAMES z)
find_library(MSM_RDKAFKA_SSL NAMES ssl)
find_library(MSM_RDKAFKA_CRYPTO NAMES crypto)
find_library(MSM_RDKAFKA_LZ4 NAMES lz4 liblz4.so.1)
find_library(MSM_RDKAFKA_SASL NAMES sasl2 libsasl2.so.2)
find_library(MSM_RDKAFKA_ZSTD NAMES zstd libzstd.so.1)
find_library(MSM_RDKAFKA_BZ2 NAMES bz2 libbz2.so.1)
foreach(d MSM_RDKAFKA_Z MSM_RDKAFKA_SSL MSM_RDKAFKA_CRYPTO MSM_RDKAFKA_LZ4 MSM_RDKAFKA_SASL MSM_RDKAFKA_ZSTD MSM_RDKAFKA_BZ2)
    if(NOT ${d})
        message(FATAL_ERROR "librdkafka 运行库缺失: ${d} 找不到（需要 zlib/OpenSSL/LZ4/Cyrus-SASL/zstd/bz2）")
    endif()
endforeach()
target_link_libraries(module_storage PUBLIC msm_core user_circular_buffer
    ${CMAKE_CURRENT_SOURCE_DIR}/../module_core/extern/lib/librdkafka++.a
    ${CMAKE_CURRENT_SOURCE_DIR}/../module_core/extern/lib/librdkafka.a
    ${MSM_RDKAFKA_Z} ${MSM_RDKAFKA_SSL} ${MSM_RDKAFKA_CRYPTO} ${MSM_RDKAFKA_LZ4}
    ${MSM_RDKAFKA_SASL} ${MSM_RDKAFKA_ZSTD} ${MSM_RDKAFKA_BZ2}
)
target_include_directories(module_storage
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
)
