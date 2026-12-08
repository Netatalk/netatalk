papd_lp_bounds_test = executable(
    'papd_lp_bounds_test',
    'test_lp_bounds.c',
    '../../etc/papd/file.c',
    include_directories: root_includes,
    dependencies: [bstring, iniparser],
    link_with: libatalk,
    c_args: ['-D_PATH_DEVPRINTER="/dev/printer"'],
    install: false,
)

test(
    'papd authentication path and hostname bounds',
    papd_lp_bounds_test,
    suite: 'unit',
)

papd_session_font_reply_test = executable(
    'papd_session_font_reply_test',
    [
        'test_session_font_reply.c',
        '../../etc/papd/file.c',
        '../../etc/papd/session.c',
    ],
    include_directories: root_includes,
    # Give the test doubles unique symbols in this executable.
    c_args: [
        '-Datp_rreq=papd_font_reply_atp_rreq',
        '-Datp_rresp=papd_font_reply_atp_rresp',
        '-Datp_rsel=papd_font_reply_atp_rsel',
        '-Datp_sreq=papd_font_reply_atp_sreq',
        '-Datp_sresp=papd_font_reply_atp_sresp',
        '-Dconnid=papd_font_reply_connid',
        '-Dlp_cancel=papd_font_reply_lp_cancel',
        '-Dlp_print=papd_font_reply_lp_print',
        '-Dmake_log_entry=papd_font_reply_make_log_entry',
        '-Doquantum=papd_font_reply_oquantum',
        '-Dps=papd_font_reply_ps',
        '-Dquantum=papd_font_reply_quantum',
        '-Dtype_configs=papd_font_reply_type_configs',
    ],
    install: false,
)

test(
    'papd oversized font-query reply',
    papd_session_font_reply_test,
    suite: 'unit',
)

if have_cups
    cups_name_test = executable(
        'cups_name_test',
        'test_cups_name.c',
        include_directories: root_includes,
        dependencies: [bstring, iniparser, cups],
        link_with: libatalk,
        c_args: ['-DSPOOLDIR="/tmp"'],
        install: false,
    )

    test('papd CUPS printer name bounds', cups_name_test, suite: 'unit')
endif
