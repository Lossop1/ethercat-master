add_executable(emaster-master main.c console.c)

target_link_libraries(
    emaster-master
    PRIVATE emaster::soem_control_session emaster::run_report emaster::session
            emaster::setpoint emaster::config emaster::messages m pthread)
target_compile_features(emaster-master PRIVATE c_std_11)
emaster_enable_strict_warnings(emaster-master)

# 交付需要一个可安装的布局：客户 cmake --install 后能直接在 PATH 里调用，
# 而不是从 build/ 里手工拷二进制。
install(TARGETS emaster-master RUNTIME DESTINATION bin)
