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
    'uams_dhx2_passwd': [passwd_deps, libgcrypt],
}
uam_links = {
    'uams_dhx2.so': have_pam ? 'uams_dhx2_pam.so' : 'uams_dhx2_passwd.so',
}

if have_pam
    uams += {'uams_dhx2_pam': [iniparser, pam, libgcrypt]}
endif

if enable_insecure_uams
    uams += {
        'uams_passwd': passwd_deps,
        'uams_randnum': [crack, libgcrypt],
        'uams_dhx_passwd': [passwd_deps, libgcrypt],
    }
    uam_links += {
        'uams_clrtxt.so': have_pam ? 'uams_pam.so' : 'uams_passwd.so',
        'uams_dhx.so': have_pam ? 'uams_dhx_pam.so' : 'uams_dhx_passwd.so',
    }

    if have_pam
        uams += {
            'uams_pam': [bstring, pam],
            'uams_dhx_pam': [pam, libgcrypt],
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
        install_symlink(
            link,
            install_dir: libdir / 'netatalk',
            pointing_to: module,
        )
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
