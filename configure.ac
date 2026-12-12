AC_INIT([svcman], [0.1.0], [devnull@example.com], [svcman])
AC_CONFIG_SRCDIR([src/main.c])
AC_CONFIG_AUX_DIR([build-aux])
AM_INIT_AUTOMAKE([foreign subdir-objects -Wall])
AC_PROG_CC
AC_PROG_INSTALL
AC_USE_SYSTEM_EXTENSIONS
PKG_PROG_PKG_CONFIG

dnl ---------------------------------------------------------------------
dnl event loop: auto | libevent | poll
dnl ---------------------------------------------------------------------
AC_ARG_WITH([eventcore],
    [AS_HELP_STRING([--with-eventcore=auto|libevent|poll],
                    [event loop backend (default: auto)])],
    [], [with_eventcore=auto])

have_libevent=no
LIBEVENT_CFLAGS=""
LIBEVENT_LIBS=""
AS_IF([test "x$with_eventcore" != xpoll], [
    AS_IF([test "x$PKG_CONFIG" != x && $PKG_CONFIG --exists "libevent >= 2.0.21" 2>/dev/null], [
        LIBEVENT_CFLAGS=`$PKG_CONFIG --cflags "libevent >= 2.0.21"`
        LIBEVENT_LIBS=`$PKG_CONFIG --libs "libevent >= 2.0.21"`
        have_libevent=yes
    ])
    AS_IF([test "x$have_libevent" = xno], [
        AC_CHECK_HEADERS([event2/event.h event2/listener.h], [
            AC_CHECK_LIB([event], [event_base_new],
                [LIBEVENT_LIBS="-levent"; have_libevent=yes])
        ])
    ])
])
AS_IF([test "x$with_eventcore" = xlibevent && test "x$have_libevent" = xno],
      [AC_MSG_ERROR([--with-eventcore=libevent requested, but libevent >= 2.0.21 was not found])])
AS_IF([test "x$have_libevent" = xyes], [AC_DEFINE([HAVE_LIBEVENT], [1], [libevent backend])])
AC_SUBST([LIBEVENT_CFLAGS])
AC_SUBST([LIBEVENT_LIBS])
AM_CONDITIONAL([USE_LIBEVENT], [test "x$have_libevent" = xyes])

dnl ---------------------------------------------------------------------
dnl INI parser: auto | inih | builtin   (auto prefers the bundled copy)
dnl ---------------------------------------------------------------------
AC_ARG_WITH([ini],
    [AS_HELP_STRING([--with-ini=auto|inih|builtin],
                    [INI parser backend (default: auto)])],
    [], [with_ini=auto])

have_inih=no
INIH_CFLAGS=""
INIH_LIBS=""
AS_CASE([$with_ini],
  [builtin], [have_inih=no],
  [inih], [
      AC_CHECK_HEADERS([ini.h], [
          AC_CHECK_LIB([inih], [ini_parse], [INIH_LIBS="-linih"; have_inih=system],
              [AC_MSG_ERROR([--with-ini=inih requested, but no inih library found])])
      ], [AC_MSG_ERROR([--with-ini=inih requested, but ini.h not found])])
  ],
  [auto], [
      AS_IF([test -f "$srcdir/third_party/inih/ini.c"], [have_inih=bundled],
        [AC_CHECK_HEADERS([ini.h], [
            AC_CHECK_LIB([inih], [ini_parse], [INIH_LIBS="-linih"; have_inih=system])
        ])])
  ]
)
AS_IF([test "x$have_inih" = xbundled],
      [AC_MSG_NOTICE([using bundled inih])])
AC_SUBST([INIH_CFLAGS])
AC_SUBST([INIH_LIBS])
AM_CONDITIONAL([USE_INIH], [test "x$have_inih" != xno])
AM_CONDITIONAL([INIH_BUNDLED], [test "x$have_inih" = xbundled])

AC_ARG_ENABLE([dbus],
  [AS_HELP_STRING([--enable-dbus],
     [build the optional D-Bus control interface (default no)])],
  [], [enable_dbus=no])

have_dbus=no
DBUS_CFLAGS=
DBUS_LIBS=
AS_IF([test "x$enable_dbus" = xyes], [
  PKG_CHECK_MODULES([DBUS], [dbus-1 >= 1.10],
    [have_dbus=yes
     AC_DEFINE([SV_WITH_DBUS], [1], [built with the optional D-Bus interface])],
    [AC_MSG_ERROR([--enable-dbus requested, but dbus-1 >= 1.10 was not found])])
])
AM_CONDITIONAL([WITH_DBUS], [test "x$have_dbus" = xyes])
AC_SUBST([DBUS_CFLAGS])
AC_SUBST([DBUS_LIBS])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT

AC_MSG_NOTICE([])
AC_MSG_NOTICE([svcman build summary])
AS_IF([test "x$have_libevent" = xyes],
      [AC_MSG_NOTICE([  eventcore : libevent])],
      [AC_MSG_NOTICE([  eventcore : poll (builtin)])])
AS_IF([test "x$have_inih" = xno],
      [AC_MSG_NOTICE([  ini       : builtin])],
      [AC_MSG_NOTICE([  ini       : inih ($have_inih)])])
AS_IF([test "x$have_dbus" = xyes],
      [AC_MSG_NOTICE([  dbus      : yes])],
      [AC_MSG_NOTICE([  dbus      : no])])
AC_MSG_NOTICE([  prefix    : $prefix])
AC_MSG_NOTICE([])
