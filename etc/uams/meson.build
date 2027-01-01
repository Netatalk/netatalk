if get_option('default_library') != 'static'
    build_shared_lib = true
else
    build_shared_lib = false
endif

if host_os == 'darwin'
    lib_suffix = 'so'
else
    lib_suffix = []
endif

passwd_deps = [bstring]
if crypt.found()
    passwd_deps += crypt
endif

uams = {
    'uams_guest': [bstring],
    'uams_srp': [libgcrypt],
}
uam_links = {'uams_dhx2': have_pam ? 'uams_dhx2_pam' : 'uams_dhx2_passwd'}

if have_passwd_auth
    uams += {'uams_dhx2_passwd': [passwd_deps, libgcrypt]}
endif

if have_pam
    pam_common = declare_dependency(
        sources: files('pam_common.c'),
        dependencies: pam,
    )
    uams += {'uams_dhx2_pam': [iniparser, pam_common, libgcrypt]}
endif

if enable_insecure_uams
    uams += {'uams_randnum': [crack, libgcrypt]}
    uam_links += {
        'uams_clrtxt': have_pam ? 'uams_pam' : 'uams_passwd',
        'uams_dhx': have_pam ? 'uams_dhx_pam' : 'uams_dhx_passwd',
    }

    if have_passwd_auth
        uams += {
            'uams_passwd': passwd_deps,
            'uams_dhx_passwd': [passwd_deps, libgcrypt],
        }
    endif

    if have_pam
        uams += {
            'uams_pam': [bstring, pam_common],
            'uams_dhx_pam': [pam_common, libgcrypt],
        }
    endif
endif

foreach uam, deps : uams
    library(
        uam,
        [uam + '.c'],
        include_directories: root_includes,
        dependencies: deps,
        name_prefix: '',
        name_suffix: lib_suffix,
        override_options: 'b_lundef=false',
        install: true,
        install_dir: libdir / 'netatalk',
    )
endforeach

if build_shared_lib
    foreach link, module : uam_links
        if module in uams
            install_symlink(
                link + '.so',
                install_dir: libdir / 'netatalk',
                pointing_to: module + '.so',
            )
        endif
    endforeach
endif

if have_krb5_uam
    library(
        'uams_gss',
        ['uams_gss.c'],
        include_directories: [gssapi_includes, root_includes],
        dependencies: [bstring, iniparser, gss_libs],
        c_args: kerberos_c_args,
        name_prefix: '',
        name_suffix: lib_suffix,
        override_options: 'b_lundef=false',
        install: true,
        install_dir: libdir / 'netatalk',
    )
endif
