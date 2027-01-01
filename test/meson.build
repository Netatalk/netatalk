if build_tests or build_fuzzing
    subdir('afpd')
endif

if build_tests
    subdir('afppasswd')
    subdir('atalkd')
    subdir('dbd')
    subdir('libatalk')
    subdir('nad')
    subdir('netatalk')
    subdir('netatalk-diag')
    subdir('uams')
    subdir('webmin_module')

    if have_iconv
        subdir('netacnv')
    endif

    if enable_appletalk
        subdir('getzones')
        subdir('macipgw')
        subdir('nbp')
        subdir('papd')
        subdir('timelord')
    endif
endif

if build_testsuite
    subdir('testsuite')
endif
