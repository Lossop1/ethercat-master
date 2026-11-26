add_executable(emaster-status status_client.c)

target_include_directories(
    emaster-status PRIVATE ${CMAKE_SOURCE_DIR}/include ${EMASTER_GENERATED_DIR})
target_compile_features(emaster-status PRIVATE c_std_11)
emaster_enable_strict_warnings(emaster-status)

# 交付需要一个可安装的布局：客户 cmake --install 后能直接在 PATH 里调用，
# 而不是从 build/ 里手工拷二进制。
install(TARGETS emaster-status RUNTIME DESTINATION bin)
