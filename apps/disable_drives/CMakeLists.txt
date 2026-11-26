add_executable(emaster-disable main.c)

# 与 emaster-scan 同理：只依赖 SOEM 本身，不读部署档、不建会话。
# 主站起不来、或者从站已经掉出 OP 的时候，它照样能把驱动器禁掉 ——
# 而那正是最需要禁用的时刻。
target_link_libraries(emaster-disable PRIVATE soem)
# 同上：不链工程库，包含路径得显式给。
target_include_directories(
    emaster-disable PRIVATE "${CMAKE_SOURCE_DIR}/include" "${EMASTER_GENERATED_DIR}")
target_compile_features(emaster-disable PRIVATE c_std_11)
emaster_enable_strict_warnings(emaster-disable)

# 交付需要一个可安装的布局：客户 cmake --install 后能直接在 PATH 里调用，
# 而不是从 build/ 里手工拷二进制。
install(TARGETS emaster-disable RUNTIME DESTINATION bin)
