cmake_minimum_required(VERSION 3.16)
project(svcman VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(SVCMAN_EVENTCORE "AUTO" CACHE STRING "event loop backend: AUTO, LIBEVENT or POLL")
set_property(CACHE SVCMAN_EVENTCORE PROPERTY STRINGS AUTO LIBEVENT POLL)
set(SVCMAN_DBUS "OFF" CACHE STRING "optional D-Bus control interface: OFF or ON")
set_property(CACHE SVCMAN_DBUS PROPERTY STRINGS OFF ON)
set(SVCMAN_INI "AUTO" CACHE STRING "INI parser: AUTO, INIH or BUILTIN")
set_property(CACHE SVCMAN_INI PROPERTY STRINGS AUTO INIH BUILTIN)

# ---------------------------------------------------------------- eventcore
set(EV_SRC src/ev_poll.c)
set(EV_LIBS "")
set(EV_NAME "poll (builtin)")
set(EV_LIB_DIRS "")

if(SVCMAN_EVENTCORE MATCHES "AUTO|LIBEVENT")
  set(LE_FOUND FALSE)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(LIBEVENT QUIET libevent>=2.0.21)
    if(LIBEVENT_FOUND)
      set(LE_FOUND TRUE)
      set(LE_CFLAGS "${LIBEVENT_CFLAGS}")
      set(LE_LIBS "${LIBEVENT_LIBRARIES}")
      set(LE_LIB_DIRS "${LIBEVENT_LIBRARY_DIRS}")
    endif()
  endif()
  if(NOT LE_FOUND)
    find_path(LIBEVENT_INCLUDE_DIR event2/event.h)
    find_library(LIBEVENT_LIBRARY NAMES event)
    if(LIBEVENT_INCLUDE_DIR AND LIBEVENT_LIBRARY)
      set(LE_FOUND TRUE)
      set(LE_CFLAGS "-I${LIBEVENT_INCLUDE_DIR}")
      set(LE_LIBS "${LIBEVENT_LIBRARY}")
    endif()
  endif()
  if(LE_FOUND)
    set(EV_SRC src/ev_libevent.c)
    set(EV_LIBS "${LE_LIBS}")
    set(EV_LIB_DIRS "${LE_LIB_DIRS}")
    set(EV_CFLAGS "${LE_CFLAGS}")
    set(EV_NAME "libevent")
  elseif(SVCMAN_EVENTCORE STREQUAL "LIBEVENT")
    message(FATAL_ERROR "SVCMAN_EVENTCORE=LIBEVENT requested but libevent >= 2.0.21 was not found")
  endif()
endif()

# --------------------------------------------------------------------- INI
set(INI_SRC src/ini_builtin.c)
set(INI_LIBS "")
set(INI_NAME "builtin")

if(SVCMAN_INI MATCHES "AUTO|INIH")
  set(INIH_FOUND FALSE)
  if(SVCMAN_INI STREQUAL "AUTO" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/inih/ini.c")
    set(INIH_FOUND TRUE)
    set(INIH_NAME "inih (bundled)")
    set(INI_SRC src/ini_inih.c third_party/inih/ini.c)
  else()
    find_path(INIH_INCLUDE_DIR ini.h)
    find_library(INIH_LIBRARY NAMES inih)
    if(INIH_INCLUDE_DIR AND INIH_LIBRARY)
      set(INIH_FOUND TRUE)
      set(INIH_NAME "inih (system)")
      set(INI_SRC src/ini_inih.c)
      set(INI_LIBS "${INIH_LIBRARY}")
      set(INIH_INCLUDE_DIR "${INIH_INCLUDE_DIR}")
    endif()
  endif()
  if(INIH_FOUND)
    set(INI_NAME "${INIH_NAME}")
  elseif(SVCMAN_INI STREQUAL "INIH")
    message(FATAL_ERROR "SVCMAN_INI=INIH requested but no inih library was found")
  endif()
endif()

# ---------------------------------------------------------------- dbus
set(DBUS_LIBS "")
set(DBUS_CFLAGS "")
set(WITH_DBUS 0)
if(SVCMAN_DBUS MATCHES "ON")
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(DBUS1 QUIET dbus-1)
  endif()
  if(DBUS1_FOUND)
    set(DBUS_LIBS ${DBUS1_LIBRARIES})
    set(DBUS_CFLAGS ${DBUS1_CFLAGS})
    set(DBUS_LIB_DIRS ${DBUS1_LIBRARY_DIRS})
    include_directories(${DBUS1_INCLUDE_DIRS})
    set(WITH_DBUS 1)
  else()
    find_path(DBUS_INCLUDE_DIR dbus/dbus.h)
    find_library(DBUS_LIBRARY NAMES dbus-1)
    if(DBUS_INCLUDE_DIR AND DBUS_LIBRARY)
      set(DBUS_CFLAGS "-I${DBUS_INCLUDE_DIR}")
      set(DBUS_LIBS ${DBUS_LIBRARY})
      set(WITH_DBUS 1)
    else()
      message(FATAL_ERROR "SVCMAN_DBUS=ON but dbus-1 was not found")
    endif()
  endif()
  message(STATUS "svcman: dbus = yes")
else()
  message(STATUS "svcman: dbus = no")
endif()

# ---------------------------------------------------------------- targets
set(COMMON_SRC
  src/util.c
  src/sockaddr.c
  src/cfg.c
  src/graph.c
  src/proc.c
  src/log.c
  src/ring.c
  src/cmd_enable.c
  src/i18n.c
  src/json.c
  src/listen.c
  src/reap.c)

set(SVCMAN_DEFS
  PREFIX="${CMAKE_INSTALL_PREFIX}"
  SVCMAN_VERSION="${PROJECT_VERSION}"
  SV_WITH_DBUS=${WITH_DBUS}
  INI_MAX_LINE=4096
  INI_ALLOW_MULTILINE=1)

add_executable(svcman
  src/main.c
  src/ctl.c
  src/peercred.c
  src/dbus.c
  ${COMMON_SRC}
  ${INI_SRC}
  ${EV_SRC})
target_include_directories(svcman PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/inih"
  ${INIH_INCLUDE_DIR})
target_compile_definitions(svcman PRIVATE ${SVCMAN_DEFS})
target_compile_options(svcman PRIVATE ${EV_CFLAGS} ${DBUS_CFLAGS})
target_link_directories(svcman PRIVATE ${EV_LIB_DIRS})
target_link_libraries(svcman PRIVATE ${EV_LIBS} ${INI_LIBS} ${DBUS_LIBS})

add_executable(svcmanctl
  src/ctl_main.c
  src/logcat.c
  ${COMMON_SRC}
  ${INI_SRC})
target_include_directories(svcmanctl PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/inih"
  ${INIH_INCLUDE_DIR})
target_compile_definitions(svcmanctl PRIVATE ${SVCMAN_DEFS})
target_link_libraries(svcmanctl PRIVATE ${INI_LIBS} ${DBUS_LIBS})

add_executable(svcmanlogd
  src/logd.c
  src/log.c
  src/ring.c
  src/util.c
  src/sockaddr.c
  src/i18n.c
  ${INI_SRC})
target_include_directories(svcmanlogd PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/inih"
  ${INIH_INCLUDE_DIR})
target_compile_definitions(svcmanlogd PRIVATE ${SVCMAN_DEFS})
target_link_libraries(svcmanlogd PRIVATE ${INI_LIBS})

install(TARGETS svcman svcmanctl svcmanlogd RUNTIME DESTINATION bin)
install(FILES etc/svcman.conf etc/svcmanlogd.conf DESTINATION etc/svcman)
install(CODE "
  foreach(d services enable-services)
    file(MAKE_DIRECTORY \"\$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/etc/svcman/\${d}\")
  endforeach()")
install(FILES
  examples/db.ini
  examples/cache.ini
  examples/web.ini
  DESTINATION share/svcman/examples)
install(CODE "
  execute_process(
    COMMAND sh \"${CMAKE_CURRENT_SOURCE_DIR}/scripts/install-service-configs.sh\"
            --prefix \"${CMAKE_INSTALL_PREFIX}\"
            --bindir \"${CMAKE_INSTALL_PREFIX}/bin\"
            --destdir \"\$ENV{DESTDIR}\"
            --src \"${CMAKE_CURRENT_SOURCE_DIR}/etc/templates\"
    RESULT_VARIABLE rc)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR \"install-service-configs.sh failed\")
  endif()")
install(FILES README.md DESTINATION share/doc/svcman)
install(FILES po/zh_CN.po DESTINATION share/locale/zh_CN/LC_MESSAGES
  RENAME svcman.po)
install(FILES po/en.po DESTINATION share/locale/en/LC_MESSAGES
  RENAME svcman.po)
install(FILES po/svcman.pot DESTINATION share/locale)

message(STATUS "svcman: eventcore=${EV_NAME}, ini=${INI_NAME}, prefix=${CMAKE_INSTALL_PREFIX}")
