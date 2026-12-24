timelord_request_test = executable(
    'timelord_request_test',
    'test_timelord.c',
    include_directories: root_includes,
    dependencies: timelord_deps,
    link_with: libatalk,
    c_args: dversion,
    install: false,
)

test('timelord time request', timelord_request_test, suite: 'unit')
