if cdata.has('HAVE_AVAHI')
    avahi_test = executable(
        'avahi_test',
        'test_avahi.c',
        include_directories: root_includes,
        dependencies: [avahi, bstring, iniparser],
        install: false,
    )

    test(
        'Avahi service registration',
        avahi_test,
        protocol: 'tap',
        suite: 'unit',
    )
endif
