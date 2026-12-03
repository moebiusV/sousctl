dnl configure.ac -- sousctl.  Copyright (c) 2026 David Walther.  ISC licence: see COPYING.
dnl configure is generated from this by autoconf and committed, so a build needs no autoconf.
AC_INIT([sousctl], [0.9.0])
AC_CONFIG_SRCDIR([sousctl.c])
AC_CONFIG_HEADERS([config.h])
AC_PROG_CC
dnl the feature-test macros (flock, popen, getopt's "+") go into config.h, not into the source
AC_USE_SYSTEM_EXTENSIONS

dnl C17, when the compiler takes it
save_CFLAGS=$CFLAGS
CFLAGS="$CFLAGS -std=c17"
AC_MSG_CHECKING([whether $CC accepts -std=c17])
AC_COMPILE_IFELSE([AC_LANG_PROGRAM([], [])], [AC_MSG_RESULT([yes])],
  [AC_MSG_RESULT([no]); CFLAGS=$save_CFLAGS])

dnl seatuya: its header is installed as PREFIX/include/seatuya/seatuya.h
AC_ARG_WITH([seatuya],
  [AS_HELP_STRING([--with-seatuya=PREFIX], [where seatuya is installed (default: this
     package's prefix, then /usr/local, then /usr)])],
  [], [with_seatuya=])
AC_MSG_CHECKING([for seatuya])
seatuya_dir=
test "x$prefix" = xNONE && my_prefix=$ac_default_prefix || my_prefix=$prefix
for d in $with_seatuya $my_prefix /usr/local /usr; do
  if test -f "$d/include/seatuya/seatuya.h"; then seatuya_dir=$d; break; fi
done
AS_IF([test -z "$seatuya_dir"],
  [AC_MSG_RESULT([no]); AC_MSG_ERROR([seatuya.h not found: install seatuya
  (https://github.com/moebiusV/seatuya) or give --with-seatuya=PREFIX])])
AC_MSG_RESULT([$seatuya_dir])
CPPFLAGS="$CPPFLAGS -I$seatuya_dir/include/seatuya"
AS_CASE([$seatuya_dir],
  [/usr], [],
  [LDFLAGS="$LDFLAGS -L$seatuya_dir/lib -Wl,-rpath,$seatuya_dir/lib"])
AC_CHECK_HEADER([seatuya.h], [], [AC_MSG_ERROR([seatuya.h in $seatuya_dir does not compile])])
AC_SEARCH_LIBS([tuya_create], [seatuya], [],
  [AC_MSG_ERROR([libseatuya not found in $seatuya_dir/lib])])
AC_SEARCH_LIBS([round], [m])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT
