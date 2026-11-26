cmake_minimum_required(VERSION 3.16)
project(psail_mon C)

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
pkg_search_module(SYSTEMD REQUIRED systemd)
pkg_get_variable(SYSTEMD_SYSTEM_UNIT_DIR systemd systemdsystemunitdir)

add_executable(psail-mon psail_mon.c)
target_link_libraries(psail-mon PRIVATE lrmc)
target_compile_options(psail-mon PRIVATE -Wall -Wextra -Werror)

add_executable(psail-monctl psail_monctl.c)
target_compile_options(psail-monctl PRIVATE -Wall -Wextra -Werror)

install(TARGETS psail-mon psail-monctl RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES psail-mon.service DESTINATION ${SYSTEMD_SYSTEM_UNIT_DIR})
install(FILES readme.txt DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/psail-mon)
