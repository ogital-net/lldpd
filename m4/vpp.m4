#
# lldp_CHECK_VPP
#
# Check for VPP VAPI library and LCP plugin headers.
#
AC_DEFUN([lldp_CHECK_VPP], [
  AS_IF([test x"$with_vpp" != x"no"], [
    AS_IF([test x"$os" != x"Linux"], [
      AC_MSG_ERROR([VPP support requires Linux])
    ])

    _save_cflags="$CFLAGS"
    _save_libs="$LIBS"
    _save_ldflags="$LDFLAGS"

    dnl Allow specifying a custom VPP prefix
    AC_ARG_WITH([vpp-prefix],
      AS_HELP_STRING([--with-vpp-prefix=DIR],
        [VPP installation prefix @<:@default=check standard paths@:>@]),
      [vpp_prefix=$withval], [vpp_prefix=""])

    AS_IF([test -n "$vpp_prefix"], [
      VAPI_CFLAGS="-I${vpp_prefix}/include"
      VAPI_LDFLAGS="-L${vpp_prefix}/lib"
    ], [
      VAPI_CFLAGS=""
      VAPI_LDFLAGS=""
    ])

    CFLAGS="$CFLAGS $VAPI_CFLAGS"
    LDFLAGS="$LDFLAGS $VAPI_LDFLAGS"

    AC_CHECK_HEADER([vapi/vapi.h], [], [
      AS_IF([test x"$with_vpp" = x"yes"], [
        AC_MSG_FAILURE([*** VPP VAPI header (vapi/vapi.h) not found.  Install vpp-dev.])
      ])
      with_vpp=no
    ])

    AS_IF([test x"$with_vpp" != x"no"], [
      AC_CHECK_LIB([vapiclient], [vapi_ctx_alloc], [], [
        AS_IF([test x"$with_vpp" = x"yes"], [
          AC_MSG_FAILURE([*** VPP VAPI library (libvapiclient) not found.  Install vpp-dev.])
        ])
        with_vpp=no
      ])
    ])

    AS_IF([test x"$with_vpp" != x"no"], [
      AC_CHECK_HEADER([vapi/lcp.api.vapi.h], [], [
        AS_IF([test x"$with_vpp" = x"yes"], [
          AC_MSG_FAILURE([*** VPP LCP VAPI header not found.  Install linux-cp plugin dev files.])
        ])
        with_vpp=no
      ], [
@%:@include <vapi/vapi.h>
      ])
    ])

    AS_IF([test x"$with_vpp" != x"no"], [
      with_vpp=yes
      VAPI_LIBS="$VAPI_LDFLAGS -lvapiclient"
      AC_DEFINE_UNQUOTED([USE_VPP], 1, [Define to enable VPP interface support])
      AC_SUBST([VAPI_CFLAGS])
      AC_SUBST([VAPI_LIBS])
    ])

    CFLAGS="$_save_cflags"
    LIBS="$_save_libs"
    LDFLAGS="$_save_ldflags"
  ])
])
