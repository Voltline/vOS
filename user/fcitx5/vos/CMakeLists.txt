# The vOS frontend of fcitx5: input contexts for the windows of the vOS window server, which it
# talks to as the session's input method (docs/display-protocol.md, "Input methods"), and the
# candidate window. Built into the fcitx5 tree by toolchain/build_fcitx5.sh.
add_fcitx5_addon(vosfrontend vosfrontend.cpp vospanel.cpp)
target_include_directories(vosfrontend PRIVATE "${VOS_SYSROOT_USR}/include")
target_link_libraries(vosfrontend Fcitx5::Core
    "${VOS_SYSROOT_USR}/lib/libvosdisplay.a" "${VOS_SYSROOT_USR}/lib/libharfbuzz.a"
    "${VOS_SYSROOT_USR}/lib/libfreetype.a" m)
install(TARGETS vosfrontend DESTINATION "${FCITX_INSTALL_ADDONDIR}")
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/vosfrontend.conf.in ${CMAKE_CURRENT_BINARY_DIR}/vosfrontend.conf @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/vosfrontend.conf" DESTINATION "${FCITX_INSTALL_PKGDATADIR}/addon")

# English (keyboard-us, which takes no keys) and a small demo pinyin
add_fcitx5_addon(vosengines vosengines.cpp)
target_link_libraries(vosengines Fcitx5::Core)
install(TARGETS vosengines DESTINATION "${FCITX_INSTALL_ADDONDIR}")
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/vosengines.conf.in ${CMAKE_CURRENT_BINARY_DIR}/vosengines.conf @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/vosengines.conf" DESTINATION "${FCITX_INSTALL_PKGDATADIR}/addon")
