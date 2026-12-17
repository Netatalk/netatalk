afpd_common_sources = files(
    'ad_cache.c',
    'afp_config.c',
    'afp_dsi.c',
    'afp_options.c',
    'afprun.c',
    'afpstats.c',
    'appl.c',
    'auth.c',
    'catsearch.c',
    'desktop.c',
    'dircache.c',
    'directory.c',
    'enumerate.c',
    'extattrs.c',
    'file.c',
    'filedir.c',
    'fork.c',
    'hash.c',
    'icon.c',
    'idle_worker.c',
    'mangle.c',
    'messages.c',
    'ofork.c',
    'pfd_cache.c',
    'status.c',
    'switch.c',
    'tickle_worker.c',
    'uam.c',
    'unix.c',
    'virtual_icon.c',
    'volume.c',
)

afpd_common_c_args = []
afpd_common_external_deps = [bstring, iniparser, libgcrypt]
afpd_common_internal_deps = []
afpd_common_link_args = []
afpd_common_includes = [root_includes]

if enable_fce
    afpd_common_sources += files(
        'fce_api.c',
        'fce_util.c',
    )
endif

if have_spotlight
    afpd_common_sources += files(
        'spotlight.c',
        'spotlight_marshalling.c',
        'spotlight_queries.c',
    )
    afpd_common_external_deps += libspotlight_backends
    afpd_common_external_deps += [talloc]
    if use_spotlight_localsearch
        afpd_common_external_deps += [glib, sparql]
    endif
    if use_spotlight_xapian
        afpd_common_external_deps += [xapian, libmagic]
    endif
endif

if have_acls
    afpd_common_sources += files('acls.c')
    afpd_common_external_deps += acl_deps
endif

if have_quota
    afpd_common_sources += files(
        'quota.c',
    )
    if not have_libquota
        afpd_common_sources += files(
            'nfsquota.c',
        )
    endif
    afpd_common_external_deps += quota_deps
endif

if have_pam
    afpd_common_sources += files('passwd_service.c')
    afpd_common_external_deps += pam
    afpd_common_includes += pam_includes
endif

if have_krb5_uam
    afpd_common_external_deps += gss
endif

if have_kerberos
    afpd_common_external_deps += kerberos
    afpd_common_c_args += kerberos_c_args
    afpd_common_includes += kerberos_includes
endif

if have_tcpwrap
    afpd_common_external_deps += wrap
endif

if use_mysql_backend
    afpd_common_external_deps += mysqlclient
endif

if threads.found()
    afpd_common_external_deps += threads
endif

if enable_appletalk
    afpd_common_sources += files('afp_asp.c')
endif

afpd_c_args = [] + afpd_common_c_args
afpd_external_deps = [] + afpd_common_external_deps
afpd_internal_deps = [] + afpd_common_internal_deps
afpd_link_args = [] + afpd_common_link_args
afpd_includes = [] + afpd_common_includes

if have_iconv
    afpd_external_deps += iconv
endif

# For dtrace probes we need to invoke dtrace on all input files, before
# linking the final executable.
#
# On meson there's currently no easy way to do this. So we build
# a static library with all the input objects, run our script to generate
# exports, and build the final executable using that static library.

libafpd = static_library(
    'afpd',
    afpd_common_sources + files('main.c'),
    include_directories: afpd_includes,
    link_with: [afpd_internal_deps, libatalk],
    dependencies: afpd_external_deps,
    c_args: [
        '-DAPPLCNAME', afpd_c_args,
        confdir,
        dversion,
        messagedir,
        statedir,
        uamdir,
    ],
    link_args: netatalk_common_link_args,
    install: false,
    build_by_default: false,
)

afpd_dtrace_input = []
afpd_objs = [libafpd.extract_all_objects(recursive: false)]
afpd_dtrace_sources = files(
    'afp_dsi.c',
    'appl.c',
    'catsearch.c',
    'dircache.c',
    'directory.c',
    'enumerate.c',
    'file.c',
    'filedir.c',
    'fork.c',
)

# As of 2/2024:
# The afp_dtrace.o file is necessary for dtrace support on Solaris, and on recent
# versions of systemtap.  (Older systemtap releases just produce an empty
# file, but that's okay.)  However, macOS's dtrace doesn't use it and doesn't
# even recognize the -G option.  So, build afp_dtrace.o except on macOS.
# This might need adjustment as other platforms add dtrace support.
#
# On at least linux we don't actually need to pass in all the objects, but
# at least on FreeBSD and Solaris we have to.

if fs.exists(meson.current_build_dir() / 'afp_dtrace.o')
    run_command(
        'rm',
        '-f', meson.current_build_dir() / 'afp_dtrace.o',
        check: true,
    )
endif

if have_dtrace and host_os != 'darwin'
    afpd_dtrace_input += custom_target(
        'afp_dtrace.o',
        input: [
            meson.project_source_root() / 'include/atalk/afp_dtrace.d',
            libafpd.extract_objects(afpd_dtrace_sources),
        ],
        output: 'afp_dtrace.o',
        command: [
            dtrace_command,
            '-C',
            '-G',
            '-o', '@OUTPUT@',
            '-s', '@INPUT@',
        ],
        install: false,
    )
    afpd_external_deps += dtrace_deps
endif

executable(
    'afpd',
    afpd_dtrace_input,
    objects: afpd_objs,
    include_directories: afpd_includes,
    link_with: [afpd_internal_deps, libatalk],
    dependencies: afpd_external_deps,
    c_args: [
        '-DAPPLCNAME', afpd_c_args,
        confdir,
        dversion,
        messagedir,
        statedir,
        uamdir,
    ],
    link_args: netatalk_common_link_args,
    link_language: use_spotlight_xapian ? 'cpp' : 'c',
    export_dynamic: true,
    install: true,
    install_dir: sbindir,
    build_rpath: rpath_libdir,
    install_rpath: rpath_libdir,
)
