if cdata.has('HAVE_AVAHI')
    avahi_test = executable(
        'avahi_test',
        'test_avahi.c',
        include_directories: root_includes,
        dependencies: [avahi, bstring, iniparser],
        c_args: [
            '-Dconvert_string=avahi_mock_convert_string',
            '-Dmake_log_entry=avahi_mock_make_log_entry',
            '-Dtype_configs=avahi_mock_type_configs',
        ],
        install: false,
    )

    test(
        'Avahi service registration',
        avahi_test,
        protocol: 'tap',
        suite: 'unit',
    )
endif
