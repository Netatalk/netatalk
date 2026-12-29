dhx_passwd_logincont_bounds_test = executable(
    'dhx_passwd_logincont_bounds_test',
    'test_dhx_logincont_bounds.c',
    include_directories: root_includes,
    dependencies: [passwd_deps, libgcrypt],
    link_with: libatalk,
    c_args: ['-DTEST_DHX_PASSWD'],
    install: false,
)

test(
    'DHX passwd login continuation bounds',
    dhx_passwd_logincont_bounds_test,
    suite: 'unit',
)

dhx_passwd_key_exchange_test = executable(
    'dhx_passwd_key_exchange_test',
    'test_dhx_key_exchange.c',
    include_directories: root_includes,
    dependencies: [passwd_deps, libgcrypt],
    link_with: libatalk,
    c_args: ['-DTEST_DHX_PASSWD'],
    install: false,
)

test(
    'DHX passwd initial key exchange',
    dhx_passwd_key_exchange_test,
    suite: 'unit',
)

dhx2_passwd_bounds_test = executable(
    'dhx2_passwd_bounds_test',
    'test_dhx2_password_bounds.c',
    include_directories: root_includes,
    dependencies: [passwd_deps, libgcrypt],
    link_with: libatalk,
    c_args: ['-DTEST_DHX2_PASSWD'],
    install: false,
)

test(
    'DHX2 passwd rejects unterminated password',
    dhx2_passwd_bounds_test,
    suite: 'unit',
)

printer_login_passwd_test = executable(
    'printer_login_passwd_test',
    'test_printer_login.c',
    include_directories: root_includes,
    dependencies: passwd_deps,
    link_with: libatalk,
    c_args: ['-DTEST_PRINTER_PASSWD'],
    install: false,
)

test(
    'passwd UAM printer login reads the name',
    printer_login_passwd_test,
    suite: 'unit',
)

printer_login_guest_test = executable(
    'printer_login_guest_test',
    'test_printer_login.c',
    include_directories: root_includes,
    dependencies: [bstring],
    link_with: libatalk,
    c_args: ['-DTEST_PRINTER_GUEST'],
    install: false,
)

test(
    'guest UAM printer login reads the name',
    printer_login_guest_test,
    suite: 'unit',
)

login_request_passwd_test = executable(
    'login_request_passwd_test',
    'test_login_request.c',
    include_directories: root_includes,
    dependencies: passwd_deps,
    link_with: libatalk,
    c_args: ['-DTEST_LOGIN_PASSWD'],
    install: false,
)

test(
    'passwd UAM FPLogin and FPLoginExt requests',
    login_request_passwd_test,
    suite: 'unit',
)

login_request_dhx_passwd_test = executable(
    'login_request_dhx_passwd_test',
    'test_login_request.c',
    include_directories: root_includes,
    dependencies: [passwd_deps, libgcrypt],
    link_with: libatalk,
    c_args: ['-DTEST_LOGIN_DHX_PASSWD'],
    install: false,
)

test(
    'DHX passwd FPLogin request',
    login_request_dhx_passwd_test,
    suite: 'unit',
)

login_request_dhx2_passwd_test = executable(
    'login_request_dhx2_passwd_test',
    'test_login_request.c',
    include_directories: root_includes,
    dependencies: [passwd_deps, libgcrypt],
    link_with: libatalk,
    c_args: ['-DTEST_LOGIN_DHX2_PASSWD'],
    install: false,
)

test(
    'DHX2 passwd FPLogin request',
    login_request_dhx2_passwd_test,
    suite: 'unit',
)

changepw_randnum_test = executable(
    'changepw_randnum_test',
    'test_changepw.c',
    include_directories: root_includes,
    dependencies: [crack, libgcrypt],
    link_with: libatalk,
    c_args: ['-DTEST_CHANGEPW_RANDNUM'],
    install: false,
)

test(
    'Randnum password change',
    changepw_randnum_test,
    suite: 'unit',
)

if have_pam
    dhx_pam_logincont_bounds_test = executable(
        'dhx_pam_logincont_bounds_test',
        'test_dhx_logincont_bounds.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [pam, libgcrypt],
        link_with: libatalk,
        c_args: ['-DTEST_DHX_PAM'],
        install: false,
    )

    test(
        'DHX PAM login continuation bounds',
        dhx_pam_logincont_bounds_test,
        suite: 'unit',
    )

    dhx_pam_key_exchange_test = executable(
        'dhx_pam_key_exchange_test',
        'test_dhx_key_exchange.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [pam, libgcrypt],
        link_with: libatalk,
        c_args: ['-DTEST_DHX_PAM'],
        install: false,
    )

    test(
        'DHX PAM initial key exchange',
        dhx_pam_key_exchange_test,
        suite: 'unit',
    )

    dhx2_pam_bounds_test = executable(
        'dhx2_pam_bounds_test',
        'test_dhx2_password_bounds.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [iniparser, pam, libgcrypt],
        link_with: libatalk,
        c_args: ['-DTEST_DHX2_PAM'],
        install: false,
    )

    test(
        'DHX2 PAM rejects unterminated password',
        dhx2_pam_bounds_test,
        suite: 'unit',
    )

    printer_login_pam_test = executable(
        'printer_login_pam_test',
        'test_printer_login.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [bstring, pam],
        link_with: libatalk,
        c_args: ['-DTEST_PRINTER_PAM'],
        install: false,
    )

    test(
        'PAM UAM printer login reads the name',
        printer_login_pam_test,
        suite: 'unit',
    )

    login_request_pam_test = executable(
        'login_request_pam_test',
        'test_login_request.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [bstring, pam],
        link_with: libatalk,
        c_args: ['-DTEST_LOGIN_PAM'],
        install: false,
    )

    test(
        'PAM UAM FPLogin and FPLoginExt requests',
        login_request_pam_test,
        suite: 'unit',
    )

    login_request_dhx_pam_test = executable(
        'login_request_dhx_pam_test',
        'test_login_request.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [pam, libgcrypt],
        link_with: libatalk,
        c_args: ['-DTEST_LOGIN_DHX_PAM'],
        install: false,
    )

    test(
        'DHX PAM FPLogin request',
        login_request_dhx_pam_test,
        suite: 'unit',
    )

    login_request_dhx2_pam_test = executable(
        'login_request_dhx2_pam_test',
        'test_login_request.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [iniparser, pam, libgcrypt],
        link_with: libatalk,
        c_args: ['-DTEST_LOGIN_DHX2_PAM'],
        install: false,
    )

    test(
        'DHX2 PAM FPLogin and FPLoginCont requests',
        login_request_dhx2_pam_test,
        suite: 'unit',
    )

    changepw_pam_test = executable(
        'changepw_pam_test',
        'test_changepw.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [bstring, pam],
        link_with: libatalk,
        c_args: ['-DTEST_CHANGEPW_PAM'],
        install: false,
    )

    test(
        'PAM UAM password change',
        changepw_pam_test,
        suite: 'unit',
    )

    changepw_dhx_pam_test = executable(
        'changepw_dhx_pam_test',
        'test_changepw.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [pam, libgcrypt],
        link_with: libatalk,
        c_args: ['-DTEST_CHANGEPW_DHX'],
        install: false,
    )

    test(
        'DHX PAM password change',
        changepw_dhx_pam_test,
        suite: 'unit',
    )

    changepw_dhx2_pam_test = executable(
        'changepw_dhx2_pam_test',
        'test_changepw.c',
        include_directories: [pam_includes, root_includes],
        dependencies: [iniparser, pam, libgcrypt],
        link_with: libatalk,
        c_args: ['-DTEST_CHANGEPW_DHX2'],
        install: false,
    )

    test(
        'DHX2 PAM password change',
        changepw_dhx2_pam_test,
        suite: 'unit',
    )
endif

if have_krb5_uam
    gss_logincont_bounds_test = executable(
        'gss_logincont_bounds_test',
        'test_gss_logincont_bounds.c',
        include_directories: [gssapi_includes, root_includes],
        dependencies: [bstring, iniparser, gss_libs],
        link_with: libatalk,
        c_args: kerberos_c_args,
        install: false,
    )

    test(
        'GSS LoginCont username and reply bounds',
        gss_logincont_bounds_test,
        suite: 'unit',
    )
endif
