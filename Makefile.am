bin_PROGRAMS = svcman svcmanctl

AM_CPPFLAGS = \
	-I$(srcdir)/include \
	-I$(srcdir)/third_party/inih \
	-DPREFIX=\"$(prefix)\" \
	-DSVCMAN_VERSION=\"$(VERSION)\" \
	-DINI_MAX_LINE=4096 \
	-DINI_ALLOW_MULTILINE=1 \
	$(LIBEVENT_CFLAGS) \
	$(INIH_CFLAGS)

COMMON_SRC = \
	src/util.c \
	src/sockaddr.c \
	src/cfg.c \
	src/graph.c \
	src/proc.c \
	src/log.c \
	src/cmd_enable.c \
	src/json.c

if INIH_BUNDLED
INI_SRC = src/ini_inih.c third_party/inih/ini.c
else
if USE_INIH
INI_SRC = src/ini_inih.c
else
INI_SRC = src/ini_builtin.c
endif
endif

if USE_LIBEVENT
EV_SRC = src/ev_libevent.c
else
EV_SRC = src/ev_poll.c
endif

svcman_SOURCES = $(COMMON_SRC) $(INI_SRC) $(EV_SRC) src/main.c src/ctl.c
svcman_LDADD = $(LIBEVENT_LIBS) $(INIH_LIBS)

svcmanctl_SOURCES = $(COMMON_SRC) $(INI_SRC) src/ctl_main.c
svcmanctl_LDADD = $(INIH_LIBS)

confdir = $(prefix)/etc/svcman
conf_DATA = etc/svcman.conf

exampledir = $(prefix)/share/svcman/examples
example_DATA = \
	examples/db.ini \
	examples/cache.ini \
	examples/web.ini

install-data-hook:
	$(MKDIR_P) $(DESTDIR)$(prefix)/etc/svcman/services
	$(MKDIR_P) $(DESTDIR)$(prefix)/etc/svcman/enable-services

uninstall-hook:
	-rmdir $(DESTDIR)$(prefix)/etc/svcman/services 2>/dev/null || true
	-rmdir $(DESTDIR)$(prefix)/etc/svcman/enable-services 2>/dev/null || true

EXTRA_DIST = \
	README.md \
	etc/svcman.conf \
	examples/db.ini \
	examples/cache.ini \
	examples/web.ini \
	scripts/install-demo.sh

CLEANFILES = *~
