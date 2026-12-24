iptoa_test = executable(
    'iptoa_test',
    'test_iptoa.c',
    '../../contrib/macipgw/util.c',
    include_directories: root_includes,
    install: false,
)

test('macipgw IPv4 address formatting', iptoa_test, suite: 'unit')

if host_os in ['freebsd', 'linux', 'netbsd', 'openbsd']
    arp_input_test = executable(
        'arp_input_test',
        'test_arp_input.c',
        '../../contrib/macipgw/atp_input.c',
        '../../contrib/macipgw/nbp_lkup_async.c',
        '../../contrib/macipgw/util.c',
        include_directories: [root_includes, macipgw_includes],
        dependencies: macipgw_deps,
        link_with: libatalk,
        install: false,
    )

    test('macipgw NBP lookup reply', arp_input_test, suite: 'unit')
endif
