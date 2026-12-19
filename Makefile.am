bin_PROGRAMS = svcman svcmanctl svcmanlogd

# automake only ships headers it knows about; these two are read by every
# translation unit, so they must travel in the tarball
noinst_HEADERS = \
	include/svcman.h \
	third_party/inih/ini.h

AM_CPPFLAGS = \
	-I$(srcdir)/include \
	-I$(srcdir)/third_party/inih \
	-DPREFIX=\"$(prefix)\" \
	-DSVCMAN_VERSION=\"$(VERSION)\" \
	-DINI_MAX_LINE=4096 \
	-DINI_ALLOW_MULTILINE=1 \
	$(LIBEVENT_CFLAGS) \
	$(INIH_CFLAGS) \
	$(DBUS_CFLAGS)

COMMON_SRC = \
	src/util.c \
	src/sockaddr.c \
	src/cfg.c \
	src/graph.c \
	src/proc.c \
	src/log.c \
	src/ring.c \
	src/cmd_enable.c \
	src/i18n.c \
	src/json.c \
	src/reap.c \
	src/listen.c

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

svcman_SOURCES = $(COMMON_SRC) $(INI_SRC) $(EV_SRC) src/main.c src/ctl.c \
	src/peercred.c src/dbus.c
svcman_LDADD = $(LIBEVENT_LIBS) $(INIH_LIBS) $(DBUS_LIBS)

svcmanctl_SOURCES = $(COMMON_SRC) $(INI_SRC) src/ctl_main.c src/logcat.c
svcmanctl_LDADD = $(INIH_LIBS)

svcmanlogd_SOURCES = $(INI_SRC) src/logd.c src/log.c src/ring.c \
	src/util.c src/sockaddr.c src/i18n.c
svcmanlogd_LDADD = $(INIH_LIBS)

confdir = $(prefix)/etc/svcman
conf_DATA = etc/svcman.conf etc/svcmanlogd.conf

exampledir = $(prefix)/share/svcman/examples
example_DATA = \
	examples/db.ini \
	examples/cache.ini \
	examples/web.ini

install-data-hook:
	$(MKDIR_P) $(DESTDIR)$(prefix)/etc/svcman/services
	$(MKDIR_P) $(DESTDIR)$(prefix)/etc/svcman/enable-services
	$(MKDIR_P) $(DESTDIR)$(localedir)/zh_CN/LC_MESSAGES
	$(MKDIR_P) $(DESTDIR)$(localedir)/en/LC_MESSAGES
	$(INSTALL_DATA) $(srcdir)/po/zh_CN.po $(DESTDIR)$(localedir)/zh_CN/LC_MESSAGES/svcman.po
	$(INSTALL_DATA) $(srcdir)/po/en.po $(DESTDIR)$(localedir)/en/LC_MESSAGES/svcman.po
	$(SHELL) $(abs_srcdir)/scripts/install-service-configs.sh \
		--prefix "$(prefix)" --bindir "$(bindir)" --destdir "$(DESTDIR)" \
		--src "$(abs_srcdir)/etc/templates"

uninstall-hook:
	-rmdir $(DESTDIR)$(prefix)/etc/svcman/services 2>/dev/null || true
	-rmdir $(DESTDIR)$(prefix)/etc/svcman/enable-services 2>/dev/null || true

EXTRA_DIST = \
	tests/smoke.sh tests/integration.sh tests/logging.sh tests/logd.sh \
	tests/autorestart.sh tests/startretries.sh tests/i18n.sh \
	tests/dbus.sh tests/builtin-services.sh tests/listen.sh tests/reap.sh \
	README.md \
	docs/dbus.md docs/access-control.md docs/user-session.md \
	etc/svcman.conf \
	etc/svcmanlogd.conf \
	etc/templates/sshd.ini etc/templates/nginx.ini \
	etc/templates/svcmanlogd.ini \
	examples/db.ini \
	examples/cache.ini \
	examples/web.ini \
	scripts/install-demo.sh \
	scripts/install-service-configs.sh \
	scripts/make-release.sh \
	po/svcman.pot po/zh_CN.po po/en.po \
	third_party/inih/LICENSE.txt

CLEANFILES = *~
