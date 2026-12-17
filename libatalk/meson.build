# bump this counter for ABI-breaking changes in patch releases;
# reset it back to 0 after bumping the major or minor version number
libatalk_soversion_bump = 0

# construct the libatalk soversion from the netatalk version number
# and the bump counter, e.g. 4.6.1 with a bump of 2 becomes 4602
netatalk_version_parts = netatalk_version.split('.')
libatalk_soversion = (
    netatalk_version_parts[0].to_int() * 1000
    + netatalk_version_parts[1].to_int() * 100
    + libatalk_soversion_bump
)

subdir('acl')
subdir('adouble')
subdir('cnid')
subdir('compat')
subdir('dsi')
subdir('util')
subdir('unicode')
subdir('vfs')

libatalk_deps = [
    bstring,
    iniparser,
    threads,
]

libatalk_libs = [
    libacl,
    libadouble,
    libcnid,
    libcompat,
    libdsi,
    libunicode,
    libutil,
    libvfs,
]
libatalk_sources = []

if have_acls
    libatalk_deps += acl_deps
endif

libatalk_deps += state_acl_deps

if libunwind.found()
    libatalk_deps += libunwind
endif

libatalk_deps += sendfile_deps

if enable_appletalk
    subdir('asp')
    subdir('atp')
    subdir('nbp')
    subdir('netddp')
    libatalk_libs += [
        libasp,
        libatp,
        libnbp,
        libnetddp,
    ]
endif

if have_spotlight
    subdir('dalloc')
    libatalk_libs += libdalloc
endif

libatalk = library(
    'atalk',
    libatalk_sources,
    include_directories: root_includes,
    dependencies: [libatalk_deps, libcnid_deps],
    link_whole: libatalk_libs,
    version: '@0@.@1@.@2@'.format(libatalk_soversion, 0, 0),
    soversion: libatalk_soversion,
    install: true,
    build_rpath: rpath_libdir,
    install_rpath: rpath_libdir,
)

if host_os == 'linux' and install_hooks
    ldconfig = find_program('ldconfig', required: false)
    if ldconfig.found()
        if run_command(ldconfig, '-N', '-X', check: false).returncode() == 0
            meson.add_install_script(ldconfig, '-v', skip_if_destdir: true)
        else
            warning(
                'You may have to run ldconfig manually for netatalk to find the libatalk shared library.',
            )
        endif
    endif
endif
